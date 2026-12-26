// SPDX-License-Identifier: LGPL-2.1-only
//
// cmd.exe batch files: frames, labels, CALL / GOTO / EXIT / SHIFT,
// SETLOCAL / ENDLOCAL and the fatal-error rules. Measured by
// tools/oracle_probe/cmd (call_goto, call_other, args, setlocal_cmd,
// exitcodes, goto_err, if_err*, el_success, el_fail).

#include "winapi/system/sysprog/cmd/cmd_interp.hpp"

namespace vitreo::winapi::sysprog::cmd {

namespace {

constexpr u32 GENERIC_READ = 0x80000000u;
constexpr u32 FILE_SHARE_READ = 1, FILE_SHARE_WRITE = 2, FILE_SHARE_DELETE = 4;
constexpr u32 OPEN_EXISTING = 3;

/// The decimal number EXIT reads: optional sign, digits, wrapped to 32 bits.
i32 exit_number(const Str& text) {
    usize i = 0;
    bool neg = false;
    if (i < text.size() && (text[i] == u'-' || text[i] == u'+')) {
        neg = text[i] == u'-';
        ++i;
    }
    u32 v = 0;
    for (; i < text.size() && text[i] >= u'0' && text[i] <= u'9'; ++i) v = v * 10u + (text[i] - u'0');
    return neg ? -static_cast<i32>(v) : static_cast<i32>(v);
}

}  // namespace

bool Interpreter::read_physical_line(BatchFrame& frame, Str& line) {
    const std::vector<u8>& bytes = *frame.bytes;
    if (frame.pos >= bytes.size()) return false;
    usize end = frame.pos;
    while (end < bytes.size() && bytes[end] != '\n') ++end;
    if (end < bytes.size()) ++end;  // keep the '\n'
    line = h.decode(h.console_output_cp(), bytes.data() + frame.pos, end - frame.pos);
    frame.pos = end;
    if (line.empty() || line.back() != u'\n') line.push_back(u'\n');
    return true;
}

namespace {

/// Further physical lines of the running batch frame, phase-1 expanded.
class FrameSource final : public Interpreter::LineSource {
public:
    explicit FrameSource(Interpreter& in) : in_(in) {}
    std::optional<Str> next(bool) override {
        if (in_.frames.empty()) return std::nullopt;
        Str raw;
        if (!in_.read_physical_line(in_.frames.back(), raw)) return std::nullopt;
        auto expanded = in_.percent_expand(raw, true, expand_error);
        if (!expanded) {
            expand_failed = true;
            return std::nullopt;
        }
        Str line;
        for (const char16_t c : *expanded)
            if (c != u'\r') line.push_back(c);
        return line;
    }

private:
    Interpreter& in_;
};

}  // namespace

void Interpreter::fatal(const SyntaxError& error) {
    switch (error.kind) {
        case SyntaxError::Kind::Unexpected: {
            Str token;
            for (const char16_t c : error.token) {
                if (c == u'\r') continue;
                if (c == u'\n') token += u"\r\n";
                else token.push_back(c);
            }
            err(token + S(" was unexpected at this time.\r\n"));
            // The phase-1 form (%VAR:=...%) also reports the command.
            if (!error.token.empty() && error.token[0] == u'=') syntax_incorrect();
            break;
        }
        case SyntaxError::Kind::Incorrect:
            syntax_incorrect();
            break;
        case SyntaxError::Kind::PathOperator:
            err(S("The following usage of the path operator in batch-parameter\r\nsubstitution is invalid: ") +
                error.token + S("\r\n\r\n\r\nFor valid formats type CALL /? or FOR /?\r\n"));
            syntax_incorrect();
            break;
        case SyntaxError::Kind::Silent:
            break;
    }
    if (!frames.empty()) {
        batch_abort = true;
        status = 255;
        errorlevel = 255;
        return;
    }
    if (error.kind == SyntaxError::Kind::Silent) {
        status = 1;
        return;
    }
    status = 255;
    errorlevel = 255;
}

void Interpreter::end_frame_locals(usize frame_depth) {
    while (!locals.empty() && locals.back().frame_depth >= frame_depth) {
        const LocalScope scope = locals.back();
        locals.pop_back();
        restore_scope(scope);
    }
}

void Interpreter::restore_scope(const LocalScope& scope) {
    // The environment block as it was: variables added since are removed,
    // changed ones set back.
    std::map<Str, std::pair<Str, Str>> saved;  // upper name -> (name, value)
    for (const Str& e : scope.environment) {
        const usize eq = e.find(u'=', 1);
        if (eq == Str::npos) continue;
        saved[to_upper(e.substr(0, eq))] = {e.substr(0, eq), e.substr(eq + 1)};
    }
    for (const Str& e : h.environment()) {
        const usize eq = e.find(u'=', 1);
        if (eq == Str::npos) continue;
        const Str name = e.substr(0, eq);
        const auto it = saved.find(to_upper(name));
        if (it == saved.end()) {
            (void)h.set_env(name, std::nullopt);
        } else if (it->second.second != e.substr(eq + 1)) {
            (void)h.set_env(it->second.first, it->second.second);
            saved.erase(it);
        } else {
            saved.erase(it);
        }
    }
    for (const auto& [up, nv] : saved) (void)h.set_env(nv.first, nv.second);
    if (!scope.directory.empty()) (void)h.set_current_directory(scope.directory);
    extensions = scope.extensions;
    delayed = scope.delayed;
}

i32 Interpreter::run_batch(const Str& path, const std::vector<Str>& args, bool call) {
    auto bytes = std::make_shared<std::vector<u8>>();
    const Handle file = h.create_file(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      OPEN_EXISTING, 0, false);
    if (file == kInvalidHandle || file == 0) {
        err_system(h.last_error());
        errorlevel = 1;
        return 1;
    }
    std::vector<u8> chunk;
    for (;;) {
        u32 got = 0;
        if (!h.read_file(file, chunk, 65536, got) || got == 0) break;
        bytes->insert(bytes->end(), chunk.begin(), chunk.begin() + got);
    }
    h.close_handle(file);

    BatchFrame frame;
    frame.path = path;
    frame.bytes = bytes;
    frame.args = args;
    frame.all_args = pending_all_args_;
    pending_all_args_.clear();
    if (!frames.empty() && !call) {
        // A batch file started without CALL replaces the running one.
        chain = Chain{frame};
        goto_pending = true;
        return 0;
    }
    const bool outer = frames.empty();
    const bool saved_echo = echo_on;
    frame.setlocal_base = locals.size();
    frames.push_back(std::move(frame));
    run_frames(frames.size());
    if (outer) {
        // Back at the command line: ECHO is what it was before the batch.
        batch_abort = false;
        echo_on = saved_echo;
    }
    return status;
}

i32 Interpreter::call_label(const Str& label_text, const Str& args) {
    if (frames.empty()) {
        err(S("Invalid attempt to call batch label outside of batch script.\r\n"));
        errorlevel = 1;
        return 1;
    }
    Str label = label_text;
    BatchFrame frame;
    frame.path = frames.back().path;
    frame.bytes = frames.back().bytes;
    frame.pos = frames.back().pos;
    Str name = label.substr(1);
    {
        usize e = 0;
        while (e < name.size() && !is_delim(name[e]) && name[e] != u'+' && name[e] != u':') ++e;
        name = name.substr(0, e);
    }
    const auto at = find_label(*frame.bytes, frame.pos, name);
    if (!at) {
        err(S("The system cannot find the batch label specified - ") + name + S("\r\n"));
        errorlevel = 1;
        return 1;
    }
    frame.pos = *at;
    frame.args.push_back(label);
    for (const Str& a : split_args(args)) frame.args.push_back(a);
    frame.all_args = trim_delims_left(args);
    frame.setlocal_base = locals.size();
    frames.push_back(std::move(frame));
    run_frames(frames.size());
    return status;
}

std::optional<usize> Interpreter::find_label(const std::vector<u8>& bytes, usize from, const Str& name) {
    const auto scan = [&](usize begin, usize end) -> std::optional<usize> {
        usize pos = begin;
        while (pos < end) {
            usize e = pos;
            while (e < bytes.size() && bytes[e] != '\n') ++e;
            const usize next = e < bytes.size() ? e + 1 : e;
            const Str line = h.decode(h.console_output_cp(), bytes.data() + pos, e - pos);
            usize i = 0;
            while (i < line.size() && (is_delim(line[i]) || line[i] == u'@')) ++i;
            if (i < line.size() && line[i] == u':') {
                ++i;
                usize j = i;
                while (j < line.size() && !is_delim(line[j]) && line[j] != u'\r' && line[j] != u'+' &&
                       line[j] != u':' && line[j] != u'&' && line[j] != u'|' && line[j] != u'<' && line[j] != u'>')
                    ++j;
                if (iequals(line.substr(i, j - i), name)) return next;
            }
            pos = next;
        }
        return std::nullopt;
    };
    if (auto r = scan(from, bytes.size())) return r;
    return scan(0, from);
}

bool Interpreter::goto_label(const Str& label) {
    BatchFrame& frame = frames.back();
    if (iequals(label, S("eof")) && extensions) {
        frame.done = true;
        goto_pending = true;
        return true;
    }
    const auto at = find_label(*frame.bytes, frame.pos, label);
    if (!at) return false;
    frame.pos = *at;
    goto_pending = true;
    return true;
}

void Interpreter::run_frames(usize depth) {
    while (frames.size() >= depth) {
        if (frames.size() > depth) break;  // never: callees pop themselves
        BatchFrame& frame = frames[depth - 1];
        if (frame.done || batch_abort || exit_requested) {
            end_frame_locals(depth);
            frames.pop_back();
            goto_pending = false;
            break;
        }
        Str raw;
        if (!read_physical_line(frame, raw)) {
            frame.done = true;
            continue;
        }
        SyntaxError error;
        auto expanded = percent_expand(raw, true, error);
        if (!expanded) {
            fatal(error);
            continue;
        }
        Str line;
        for (const char16_t c : *expanded)
            if (c != u'\r') line.push_back(c);
        FrameSource source(*this);
        bool empty = false;
        NodePtr node = parse_statement(line, source, error, empty);
        if (node == nullptr) {
            if (!empty) fatal(error);
            continue;
        }
        echo_command(*node);
        goto_pending = false;
        execute(node);
        if (chain) {
            // Replace this frame with the chained batch file.
            end_frame_locals(depth);
            BatchFrame next = std::move(chain->frame);
            chain.reset();
            next.setlocal_base = locals.size();
            frames[depth - 1] = std::move(next);
            goto_pending = false;
            continue;
        }
        if (goto_pending) goto_pending = false;
    }
}

// ---- built-ins that drive batch control ---------------------------------------

i32 Interpreter::bi_call(const Str& args, const Str&) {
    Str text = trim_delims_left(args);
    if (text.empty()) {
        errorlevel = 1;
        return 1;
    }
    if (text[0] == u':' && extensions) {
        Str label, rest;
        usize e = 0;
        while (e < text.size() && !is_delim(text[e])) ++e;
        label = text.substr(0, e);
        rest = text.substr(e);
        // CALL's second expansion of the arguments.
        SyntaxError error;
        const auto again = percent_expand(rest, !frames.empty(), error);
        return call_label(label, again.value_or(rest));
    }
    // Phase 6: a second percent expansion, then the command runs as if
    // typed, with batch files called (they return here).
    SyntaxError error;
    const auto again = percent_expand(text, !frames.empty(), error);
    if (!again) {
        fatal(error);
        return status;
    }
    // An operator that reaches CALL only through an escape (call x ^& y)
    // makes the CALL do nothing (args probe).
    {
        bool quoted = false;
        for (const char16_t c : *again) {
            if (c == u'"') quoted = !quoted;
            else if (!quoted && (c == u'&' || c == u'|' || c == u'<' || c == u'>')) return 0;
        }
    }
    errorlevel = 0;
    const bool saved = call_mode_;
    call_mode_ = true;
    Str token, rest;
    split_command(*again, token, rest);
    const i32 s = token.empty() ? 0 : run_command(token, rest, nullptr);
    call_mode_ = saved;
    return s;
}

i32 Interpreter::bi_goto(const Str& args, const Str&) {
    Str text = trim_delims_left(args);
    if (!text.empty() && text[0] == u':') text = text.substr(1);
    usize e = 0;
    while (e < text.size() && !is_delim(text[e]) && text[e] != u'+' && text[e] != u':') ++e;
    const Str label = text.substr(0, e);
    if (frames.empty()) return 1;
    if (label.empty()) {
        err(S("No batch label specified to GOTO command.\r\n"));
        errorlevel = 1;
        batch_abort = true;
        return 1;
    }
    if (!goto_label(label)) {
        err(S("The system cannot find the batch label specified - ") + label + S("\r\n"));
        errorlevel = 1;
        batch_abort = true;
        return 1;
    }
    return 0;
}

i32 Interpreter::bi_exit(const Str& args, const Str&) {
    const std::vector<Str> w = words(args);
    usize i = 0;
    bool b = false;
    if (i < w.size() && iequals(w[i], S("/b"))) {
        b = true;
        ++i;
    }
    const bool have = i < w.size();
    const i32 n = have ? exit_number(w[i]) : 0;
    if (b && !frames.empty()) {
        if (have) errorlevel = n;
        frames.back().done = true;
        goto_pending = true;
        return have ? n : 0;
    }
    exit_requested = true;
    exit_code = have ? n : (b ? errorlevel : 0);
    if (have || b) errorlevel = exit_code;
    status = exit_code;
    return exit_code;
}

i32 Interpreter::bi_shift(const Str& args, const Str&) {
    if (frames.empty()) return 0;
    BatchFrame& f = frames.back();
    const Str t = trim_blanks(args);
    if (t.size() >= 2 && t[0] == u'/' && extensions) {
        if (t.size() != 2 || t[1] < u'0' || t[1] > u'8') {
            err(S("Invalid parameter to SHIFT command\r\n"));
            errorlevel = 1;
            return 1;
        }
        const usize n = static_cast<usize>(t[1] - u'0') + f.shift;
        if (n < f.args.size()) f.args.erase(f.args.begin() + static_cast<std::ptrdiff_t>(n));
        return 0;
    }
    ++f.shift;
    return 0;
}

i32 Interpreter::bi_setlocal(const Str& args, const Str&) {
    bool ext = extensions, del = delayed;
    for (const Str& w : words(args)) {
        if (iequals(w, S("ENABLEEXTENSIONS"))) ext = true;
        else if (iequals(w, S("DISABLEEXTENSIONS"))) ext = false;
        else if (iequals(w, S("ENABLEDELAYEDEXPANSION"))) del = true;
        else if (iequals(w, S("DISABLEDELAYEDEXPANSION"))) del = false;
        else {
            err(S("Invalid parameter to SETLOCAL command\r\n"));
            errorlevel = 1;
            return 1;
        }
    }
    errorlevel = 0;
    if (frames.empty()) return 0;
    LocalScope scope;
    scope.environment = h.environment();
    scope.directory = h.current_directory();
    scope.extensions = extensions;
    scope.delayed = delayed;
    scope.frame_depth = frames.size();
    locals.push_back(std::move(scope));
    extensions = ext;
    delayed = del;
    return 0;
}

i32 Interpreter::bi_endlocal(const Str&, const Str&) {
    if (frames.empty() || locals.empty()) return 0;
    if (locals.back().frame_depth != frames.size()) return 0;
    const LocalScope scope = locals.back();
    locals.pop_back();
    restore_scope(scope);
    return 0;
}

}  // namespace vitreo::winapi::sysprog::cmd
