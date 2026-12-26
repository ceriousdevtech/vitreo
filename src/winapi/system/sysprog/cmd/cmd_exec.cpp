// SPDX-License-Identifier: LGPL-2.1-only
//
// cmd.exe phases 3-7: echo, redirection, the && || | operators, built-in
// dispatch, external programs and pipes. Rules measured by
// tools/oracle_probe/cmd (redirect, redir_el, pipes, unknown_cmd, exitcodes,
// cmdcmdline, echo_on*).

#include "winapi/system/sysprog/cmd/cmd_interp.hpp"

#include <cstdio>

namespace vitreo::winapi::sysprog::cmd {

namespace {

constexpr u32 GENERIC_READ = 0x80000000u;
constexpr u32 GENERIC_WRITE = 0x40000000u;
constexpr u32 FILE_SHARE_READ = 1, FILE_SHARE_WRITE = 2;
constexpr u32 CREATE_ALWAYS = 2, OPEN_EXISTING = 3, OPEN_ALWAYS = 4;
constexpr u32 FILE_ATTRIBUTE_NORMAL = 0x80;

[[nodiscard]] Str hex8(u32 v) {
    static const char* kDigits = "0123456789ABCDEF";
    Str s(8, u'0');
    for (int i = 7; i >= 0; --i) {
        s[static_cast<usize>(i)] = static_cast<char16_t>(kDigits[v & 0xF]);
        v >>= 4;
    }
    return s;
}

}  // namespace

// ---- output -----------------------------------------------------------------

void Interpreter::write_to(int n, const Str& text) {
    const Handle handle = handle_of(n);
    if (handle == 0 || handle == kInvalidHandle || text.empty()) return;
    auto it = console_cache_.find(handle);
    bool console = false;
    if (it == console_cache_.end()) {
        console = h.is_console(handle);
        console_cache_[handle] = console;
    } else {
        console = it->second;
    }
    if (console) {
        (void)h.write_console(handle, text);
        return;
    }
    if (unicode_output) {
        std::vector<u8> bytes;
        bytes.reserve(text.size() * 2);
        for (const char16_t c : text) {
            bytes.push_back(static_cast<u8>(c & 0xFF));
            bytes.push_back(static_cast<u8>(c >> 8));
        }
        (void)h.write_file(handle, bytes.data(), bytes.size());
        return;
    }
    const std::vector<u8> bytes = h.encode(h.console_output_cp(), text);
    (void)h.write_file(handle, bytes.data(), bytes.size());
}

void Interpreter::write_bytes(int n, const u8* data, usize size) {
    const Handle handle = handle_of(n);
    if (handle == 0 || handle == kInvalidHandle || size == 0) return;
    if (h.is_console(handle)) {
        (void)h.write_console(handle, h.decode(h.console_output_cp(), data, size));
        return;
    }
    (void)h.write_file(handle, data, size);
}

Str Interpreter::system_text(u32 error) {
    Str m = h.system_message(error);
    while (!m.empty() && (m.back() == u'\n' || m.back() == u'\r' || m.back() == u' ')) m.pop_back();
    return m;
}

void Interpreter::err_system(u32 error) { err(system_text(error) + u"\r\n"); }

void Interpreter::syntax_incorrect() { err(S("The syntax of the command is incorrect.\r\n")); }

void Interpreter::unimplemented(const char* what) {
    for (const auto& s : unimplemented_seen_)
        if (s == what) return;
    unimplemented_seen_.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED cmd.exe: %s\n", what);
}

Str Interpreter::full(const Str& path) {
    const Str f = h.full_path(path);
    return f.empty() ? path : f;
}

// ---- redirection ------------------------------------------------------------

class Interpreter::Redirection {
public:
    Redirection(Interpreter& in, const std::vector<Redirect>& list) : in_(in) {
        for (int i = 0; i < 10; ++i) saved_[i] = in.handles_[i];
        if (list.empty()) return;
        for (usize k = 0; k < list.size(); ++k) {
            const Redirect& r = list[k];
            // A handle redirected again later is only opened the last time
            // ("echo x>a>b" does not create a; redirect probe), unless a
            // duplication in between refers to it.
            bool superseded = false;
            for (usize l = k + 1; l < list.size(); ++l) {
                if (list[l].dup == r.handle) break;
                if (list[l].handle == r.handle) {
                    superseded = true;
                    break;
                }
            }
            if (superseded) continue;
            Handle target = kInvalidHandle;
            if (r.dup >= 0) {
                const Handle src = in.handles_[r.dup];
                if (src == 0 || src == kInvalidHandle) {
                    in.err(S("The handle could not be duplicated\r\nduring redirection of handle ") +
                           to_str(r.handle) + S(".\r\n"));
                    ok_ = false;
                    break;
                }
                target = in.h.duplicate_handle(src, true);
                if (target == 0 || target == kInvalidHandle) {
                    in.err_system(in.h.last_error());
                    ok_ = false;
                    break;
                }
            } else {
                const Str path = strip_quotes(in.late_expand(r.target));
                u32 access = GENERIC_WRITE, disposition = CREATE_ALWAYS;
                if (r.kind == Redirect::Kind::In) {
                    access = GENERIC_READ;
                    disposition = OPEN_EXISTING;
                } else if (r.kind == Redirect::Kind::Append) {
                    disposition = OPEN_ALWAYS;
                }
                target = in.h.create_file(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE, disposition,
                                          FILE_ATTRIBUTE_NORMAL, true);
                if (target == kInvalidHandle || target == 0) {
                    in.err_system(in.h.last_error());
                    ok_ = false;
                    break;
                }
                if (r.kind == Redirect::Kind::Append) (void)in.h.seek_end(target);
            }
            opened_.push_back(target);
            in.handles_[r.handle] = target;
        }
        if (!ok_) {
            restore();
            return;
        }
        for (int i = 0; i < 3; ++i)
            if (in.handles_[i] != saved_[i]) in.h.set_std_handle(i, in.handles_[i]);
        in.console_cache_.clear();
        applied_ = true;
    }
    ~Redirection() { restore(); }
    Redirection(const Redirection&) = delete;
    Redirection& operator=(const Redirection&) = delete;

    [[nodiscard]] bool ok() const { return ok_; }

    void restore() {
        if (restored_) return;
        restored_ = true;
        if (applied_)
            for (int i = 0; i < 3; ++i)
                if (in_.handles_[i] != saved_[i]) in_.h.set_std_handle(i, saved_[i]);
        for (int i = 0; i < 10; ++i) in_.handles_[i] = saved_[i];
        for (const Handle x : opened_) in_.h.close_handle(x);
        in_.console_cache_.clear();
    }

private:
    Interpreter& in_;
    Handle saved_[10] = {};
    std::vector<Handle> opened_;
    bool ok_ = true;
    bool applied_ = false;
    bool restored_ = false;
};

// ---- echo ---------------------------------------------------------------------

bool Interpreter::echo_visible(const Node& node) const { return echo_on && !node.quiet; }

void Interpreter::echo_command(const Node& node) {
    if (!echo_visible(node)) return;
    out(S("\r\n") + prompt_text() + render(node) + S("\r\n"));
}

// ---- execution ------------------------------------------------------------------

i32 Interpreter::execute(const NodePtr& node) {
    if (node == nullptr) return 0;
    if (goto_pending || batch_abort || exit_requested) return status;
    switch (node->type) {
        case Node::Type::Simple: return status = execute_simple(*node);
        case Node::Type::Block: return status = execute_block(*node);
        case Node::Type::If: return status = execute_if(*node);
        case Node::Type::For: return status = execute_for(*node);
        case Node::Type::Seq:
        case Node::Type::Newline: {
            execute(node->left);
            if (goto_pending || batch_abort || exit_requested) return status;
            return execute(node->right);
        }
        case Node::Type::And: {
            const i32 s = execute(node->left);
            if (goto_pending || batch_abort || exit_requested) return status;
            if (s != 0) return s;
            return execute(node->right);
        }
        case Node::Type::Or: {
            redirect_failed_ = false;
            const i32 s = execute(node->left);
            if (goto_pending || batch_abort || exit_requested) return status;
            if (s == 0) return s;
            // A failed redirection leaves ERRORLEVEL alone unless || runs
            // (redir_el probe).
            if (redirect_failed_) errorlevel = 1;
            redirect_failed_ = false;
            return execute(node->right);
        }
        case Node::Type::Pipe: return status = execute_pipe(*node);
    }
    return 0;
}

i32 Interpreter::execute_block(const Node& node) {
    Redirection r(*this, node.redirects);
    if (!r.ok()) {
        redirect_failed_ = true;
        return 1;
    }
    return execute(node.left);
}

i32 Interpreter::execute_simple(const Node& node) {
    if (node.is_rem) {
        if (iequals(trim_blanks(node.args), S("/?"))) usage(S("REM"), false);
        return 0;
    }
    const Str text = late_expand(node.command + node.args);
    Redirection r(*this, node.redirects);
    if (!r.ok()) {
        redirect_failed_ = true;
        return 1;
    }
    Str token, rest;
    split_command(text, token, rest);
    if (token.empty()) return 0;
    return run_command(token, rest, &node);
}

const Interpreter::BuiltinEntry* Interpreter::find_builtin(const Str& token) const {
    for (const BuiltinEntry* b = builtin_table(); b->name != nullptr; ++b)
        if (iequals(token, S(b->name))) return b;
    return nullptr;
}

i32 Interpreter::run_command(const Str& token, const Str& args, const Node* origin) {
    (void)origin;
    const BuiltinEntry* b = find_builtin(token);
    if (b != nullptr && (!b->needs_extensions || extensions)) {
        const Str first = words(args).empty() ? Str{} : words(args).front();
        if (first == u"/?" && !iequals(token, S("echo"))) {
            usage(to_upper(token), false);
            return 0;
        }
        if (iequals(token, S("echo")) && trim_blanks(args) == u"/?") {
            usage(S("ECHO"), false);
            return 0;
        }
        return (this->*(b->fn))(args, token);
    }
    return run_external(token, args, call_mode_);
}

i32 Interpreter::run_line(const Str& text, bool batch_rules) {
    struct OneLine final : LineSource {
        std::optional<Str> next(bool) override { return std::nullopt; }
    } source;
    SyntaxError error;
    Str line = text;
    if (line.empty() || line.back() != u'\n') line.push_back(u'\n');
    (void)batch_rules;
    bool empty = false;
    NodePtr node = parse_statement(line, source, error, empty);
    if (node == nullptr) {
        if (empty) return 0;
        fatal(error);
        return status;
    }
    return execute(node);
}

Str Interpreter::interpreter_path() {
    if (auto c = h.get_env(u"COMSPEC"); c && !c->empty()) return *c;
    return h.module_path();
}

Str Interpreter::search_command(const Str& name, bool& path_missing) {
    path_missing = false;
    const Str pathext_text = h.get_env(u"PATHEXT").value_or(S(".COM;.EXE;.BAT;.CMD;.VBS;.VBE;.JS;.JSE;.WSF;.WSH;.MSC"));
    std::vector<Str> exts;
    for (const Str& e : split(pathext_text, u';'))
        if (!e.empty()) exts.push_back(e);
    const Str leaf = leaf_part(name);
    const bool has_ext = leaf.find(u'.') != Str::npos;
    bool ext_known = false;
    if (has_ext) {
        const Str ext = leaf.substr(leaf.find_last_of(u'.'));
        for (const Str& e : exts)
            if (iequals(e, ext)) ext_known = true;
    }
    const auto is_file = [&](const Str& p) {
        const u32 a = h.file_attributes(p);
        return a != 0xFFFFFFFFu && (a & 0x10u) == 0;
    };
    const auto try_dir = [&](const Str& base) -> Str {
        if (ext_known && is_file(base)) return base;
        for (const Str& e : exts)
            if (is_file(base + e)) return base + e;
        if (has_ext && !ext_known && is_file(base)) return base;
        return {};
    };
    if (name.find_first_of(u"\\/:") != Str::npos) {
        const Str dir = dir_part(name);
        if (!dir.empty()) {
            const u32 a = h.file_attributes(dir);
            if (a == 0xFFFFFFFFu || (a & 0x10u) == 0) {
                path_missing = true;
                return {};
            }
        }
        const Str f = try_dir(name);
        return f.empty() ? Str{} : full(f);
    }
    if (!h.get_env(u"NoDefaultCurrentDirectoryInExePath")) {
        const Str f = try_dir(name);
        if (!f.empty()) return full(f);
    }
    if (const auto path = h.get_env(u"PATH")) {
        for (Str dir : split(*path, u';')) {
            dir = strip_quotes(dir);
            if (dir.empty()) continue;
            const Str f = try_dir(join_path(dir, name));
            if (!f.empty()) return full(f);
        }
    }
    return {};
}

i32 Interpreter::spawn(const Str& application, const Str& command_line, bool wait, u32* error) {
    ProcessRequest req;
    req.application = application;
    req.command_line = command_line;
    req.inherit_handles = true;
    u32 pid = 0;
    const Handle process = h.create_process(req, pid);
    if (process == 0) {
        if (error) *error = h.last_error();
        return -1;
    }
    if (error) *error = 0;
    if (!wait) {
        h.close_handle(process);
        return 0;
    }
    h.wait(process);
    const u32 code = h.exit_code(process);
    h.close_handle(process);
    (void)h.set_env(u"=ExitCode", hex8(code));
    return as_status(code);
}

i32 Interpreter::run_external(const Str& command, const Str& args, bool call) {
    const Str name = strip_quotes(command);
    bool path_missing = false;
    const Str found = name.empty() || has_wildcards(name) ? Str{} : search_command(name, path_missing);
    if (found.empty()) {
        if (path_missing) {
            err(S("The system cannot find the path specified.\r\n"));
            errorlevel = call ? 1 : 3;
            return 1;
        }
        err(u"'" + command + S("' is not recognized as an internal or external command,\r\noperable program or batch file.\r\n"));
        errorlevel = call ? 1 : 9009;
        return 1;
    }
    const Str ext = to_lower(found.substr(found.find_last_of(u'.') == Str::npos ? found.size() : found.find_last_of(u'.')));
    if (ext == u".bat" || ext == u".cmd") {
        std::vector<Str> argv;
        argv.push_back(command);
        for (const Str& a : split_args(args)) argv.push_back(a);
        pending_all_args_ = trim_delims_left(args);
        return run_batch(found, argv, call);
    }
    const Str cmdline = command + (args.empty() ? Str{} : u" " + args);
    if (ext == u".exe" || ext == u".com" || h.image_subsystem(found) != 0) {
        // Interactive mode does not wait for a GUI program.
        bool wait = true;
        if (interactive && frames.empty() && h.image_subsystem(found) == 2) wait = false;
        u32 error = 0;
        const i32 code = spawn(found, cmdline, wait, &error);
        if (code == -1 && error != 0) {
            err_system(error);
            errorlevel = static_cast<i32>(error);
            return 1;
        }
        errorlevel = code;
        return code;
    }
    // A document: its association (ShellExecuteEx).
    ShellRequest req;
    req.file = found;
    req.parameters = trim_delims_left(args);
    const auto process = h.shell_execute(req);
    if (!process) {
        err_system(h.last_error());
        errorlevel = static_cast<i32>(h.last_error());
        return 1;
    }
    if (*process != 0) {
        if (!frames.empty()) {
            h.wait(*process);
            errorlevel = as_status(h.exit_code(*process));
        }
        h.close_handle(*process);
    }
    return 0;
}

bool Interpreter::capture(const Str& text, std::vector<u8>& output) {
    Handle r = 0, w = 0;
    if (!h.create_pipe(r, w)) return false;
    h.set_inherit(r, false);
    const Handle saved = handles_[1];
    handles_[1] = w;
    h.set_std_handle(1, w);
    const Str comspec = interpreter_path();
    ProcessRequest req;
    req.application = comspec;
    req.command_line = comspec + S(" /c ") + text;
    u32 pid = 0;
    const Handle process = h.create_process(req, pid);
    handles_[1] = saved;
    h.set_std_handle(1, saved);
    console_cache_.clear();
    h.close_handle(w);
    if (process == 0) {
        h.close_handle(r);
        return false;
    }
    std::vector<u8> chunk;
    for (;;) {
        u32 got = 0;
        if (!h.read_file(r, chunk, 4096, got) || got == 0) break;
        output.insert(output.end(), chunk.begin(), chunk.begin() + got);
    }
    h.close_handle(r);
    h.wait(process);
    h.close_handle(process);
    return true;
}

// ---- pipes ------------------------------------------------------------------------

i32 Interpreter::execute_pipe(const Node& node) {
    std::vector<Handle> processes;
    std::vector<Handle> pipe_handles;
    // Flatten a | b | c into its commands, left to right.
    std::vector<const Node*> sides;
    const std::function<void(const Node&)> flatten = [&](const Node& n) {
        if (n.type == Node::Type::Pipe) {
            flatten(*n.left);
            flatten(*n.right);
        } else {
            sides.push_back(&n);
        }
    };
    flatten(node);
    std::vector<Handle> reads(sides.size(), 0), writes(sides.size(), 0);
    for (usize i = 0; i + 1 < sides.size(); ++i) {
        Handle r = 0, w = 0;
        if (!h.create_pipe(r, w)) {
            err_system(h.last_error());
            for (const Handle x : pipe_handles) h.close_handle(x);
            return 1;
        }
        writes[i] = w;
        reads[i + 1] = r;
        pipe_handles.push_back(r);
        pipe_handles.push_back(w);
    }
    const Str comspec = interpreter_path();
    for (usize i = 0; i < sides.size(); ++i) {
        const Node& side = *sides[i];
        for (const Handle x : pipe_handles) h.set_inherit(x, x == reads[i] || x == writes[i]);
        const Handle saved0 = handles_[0], saved1 = handles_[1];
        if (reads[i] != 0) {
            handles_[0] = reads[i];
            h.set_std_handle(0, reads[i]);
        }
        if (writes[i] != 0) {
            handles_[1] = writes[i];
            h.set_std_handle(1, writes[i]);
        }
        ProcessRequest req;
        bool direct = false;
        if (side.type == Node::Type::Simple && side.redirects.empty() && !side.is_rem) {
            // An external program runs directly; anything else in a child
            // cmd.exe (cmd /S /D /c" <command>").
            const Str text = late_expand(side.command + side.args);
            Str token, rest;
            split_command(text, token, rest);
            if (find_builtin(token) == nullptr) {
                bool missing = false;
                const Str found = search_command(strip_quotes(token), missing);
                const Str ext = found.size() >= 4 ? to_lower(found.substr(found.size() - 4)) : Str{};
                if (!found.empty() && ext != u".bat" && ext != u".cmd") {
                    req.application = found;
                    req.command_line = token + (rest.empty() ? Str{} : u" " + rest);
                    direct = true;
                }
            }
        }
        if (!direct) {
            Node copy = side;
            const Str text = render_substituted(copy);
            req.application = comspec;
            req.command_line = comspec + S(" /S /D /c\" ") + text + S("\"");
        }
        req.inherit_handles = true;
        u32 pid = 0;
        const Handle p = h.create_process(req, pid);
        if (p == 0) {
            const u32 e = h.last_error();
            if (direct) err_system(e);
        } else {
            processes.push_back(p);
        }
        handles_[0] = saved0;
        handles_[1] = saved1;
        h.set_std_handle(0, saved0);
        h.set_std_handle(1, saved1);
        console_cache_.clear();
    }
    for (const Handle x : pipe_handles) h.close_handle(x);
    i32 code = 0;
    for (usize i = 0; i < processes.size(); ++i) {
        h.wait(processes[i]);
        if (i + 1 == processes.size()) code = as_status(h.exit_code(processes[i]));
        h.close_handle(processes[i]);
    }
    if (processes.empty()) code = 1;
    errorlevel = code;
    return code;
}

Str Interpreter::render_substituted(const Node& node) {
    // The command as a pipe's child cmd.exe gets it, FOR variables
    // substituted: commands keep their own argument text, operators add
    // one space after themselves and blocks are framed "( ... )" (pipes
    // probe: "(echo a & echo b) | ..." gives the child "a ").
    const std::function<Str(const Node&)> pipe_text = [&](const Node& n) -> Str {
        switch (n.type) {
            case Node::Type::Simple: {
                Str t = n.command + n.args;
                for (const Redirect& r : n.redirects) {
                    if (!t.empty() && t.back() != u' ') t.push_back(u' ');
                    Str rs = render_redirect_text(r);
                    t += rs;
                }
                return t;
            }
            case Node::Type::Block: return S("( ") + (n.left ? pipe_text(*n.left) : Str{}) + S(" )");
            case Node::Type::Seq:
            case Node::Type::Newline: return pipe_text(*n.left) + S("& ") + pipe_text(*n.right);
            case Node::Type::And: return pipe_text(*n.left) + S("&& ") + pipe_text(*n.right);
            case Node::Type::Or: return pipe_text(*n.left) + S("|| ") + pipe_text(*n.right);
            case Node::Type::Pipe: return pipe_text(*n.left) + S("| ") + pipe_text(*n.right);
            default: {
                Str t = render(n);
                if (!t.empty() && t.back() == u' ') t.pop_back();
                return t;
            }
        }
    };
    return for_substitute(pipe_text(node));
}

}  // namespace vitreo::winapi::sysprog::cmd
