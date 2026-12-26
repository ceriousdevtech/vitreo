// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file cmd_interp.hpp
/// @brief cmd.exe's interpreter state, parse tree and phases (internal).
///
/// Phases (the order cmd.exe processes a line in):
///  1. percent expansion of each physical line as it is read (batch
///     parameters, %VAR% with :~ and := modifiers, %%);
///  2. parsing: ^ escapes and continuation, quotes, @, labels, blocks,
///     IF / FOR / REM, redirections, & && || |;
///  3. echo of the parsed command when ECHO is on;
///  4. FOR variable substitution in the body being run;
///  5. delayed (!VAR!) expansion when enabled;
///  6. CALL's second percent expansion;
///  7. execution.

#include "winapi/system/sysprog/cmd/cmd_host.hpp"
#include "winapi/system/sysprog/cmd/cmd_text.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::sysprog::cmd {

struct Redirect {
    enum class Kind { Out, Append, In };
    int handle = 1;
    Kind kind = Kind::Out;
    Str target;          ///< file name (unexpanded for phase 4/5)
    int dup = -1;        ///< >&n / <&n
};

struct Node;
using NodePtr = std::shared_ptr<Node>;

struct Node {
    enum class Type { Simple, Block, If, For, Seq, Newline, And, Or, Pipe };
    Type type = Type::Simple;
    bool quiet = false;                 ///< '@' prefix
    std::vector<Redirect> redirects;

    // Simple: the command text after phase 2 (carets removed, quotes kept),
    // the command token then the argument text with its leading delimiter.
    Str command;
    Str args;
    bool is_rem = false;

    // Block / binary nodes.
    NodePtr left;    ///< block body, binary left, IF then, FOR body
    NodePtr right;   ///< binary right, IF else

    // IF.
    enum class Cond { Compare, Errorlevel, Exist, Defined, CmdExtVersion };
    Cond cond = Cond::Compare;
    bool if_not = false;
    bool if_icase = false;
    Str op;          ///< "==", "EQU", "NEQ", "LSS", "LEQ", "GTR", "GEQ"
    Str lhs, rhs;    ///< operands (rhs unused for single-operand conditions)
    bool has_else = false;

    // FOR.
    char16_t for_kind = 0;   ///< 0, 'D', 'R', 'L', 'F'
    Str for_root;            ///< /R path (may be empty)
    Str for_options;         ///< /F options string (with its quotes)
    Str for_var;             ///< the variable letter (without %)
    Str for_set;             ///< text between the parentheses
};

/// A syntax error found while parsing a statement.
struct SyntaxError {
    enum class Kind { Unexpected, Incorrect, Silent, PathOperator };
    Kind kind = Kind::Incorrect;
    Str token;     ///< for Unexpected / PathOperator
};

/// One batch invocation (a batch file or a CALLed label).
struct BatchFrame {
    Str path;                      ///< full path of the file
    std::shared_ptr<std::vector<u8>> bytes;
    usize pos = 0;
    std::vector<Str> args;         ///< args[0] = %0
    Str all_args;                  ///< %*: the argument text without leading delimiters
    usize shift = 0;
    usize setlocal_base = 0;
    bool done = false;
};

/// One SETLOCAL.
struct LocalScope {
    std::vector<Str> environment;
    Str directory;
    bool extensions = true;
    bool delayed = false;
    usize frame_depth = 0;
};

/// The active FOR variables (innermost last).
struct ForVar {
    Str name;
    Str value;
};

class Interpreter {
public:
    explicit Interpreter(CmdHost& host);
    u32 run();

    // ---- output (cmd_exec.cpp) --------------------------------------------
    void out(const Str& text) { write_to(1, text); }
    void err(const Str& text) { write_to(2, text); }
    void write_to(int handle, const Str& text);
    void write_bytes(int handle, const u8* data, usize size);
    /// The system message for @p error (FormatMessage text) + CRLF on stderr.
    void err_system(u32 error);
    [[nodiscard]] Str system_text(u32 error);
    [[nodiscard]] Handle handle_of(int n) const { return n >= 0 && n < 10 ? handles_[n] : kInvalidHandle; }

    CmdHost& h;

    // ---- state ------------------------------------------------------------
    bool echo_on = true;
    bool extensions = true;
    bool delayed = false;
    bool unicode_output = false;
    bool verify_on = false;
    bool interactive = false;       ///< reading commands from stdin
    bool command_mode = false;      ///< /c or /k: the command line is being run
    i32 errorlevel = 0;
    i32 status = 0;                 ///< the last command's result (cmd /c exit code)
    bool exit_requested = false;    ///< EXIT without /B
    i32 exit_code = 0;
    Str cmdcmdline;
    std::vector<BatchFrame> frames;
    std::vector<LocalScope> locals;
    std::vector<Str> dir_stack;     ///< PUSHD
    std::vector<ForVar> for_vars;
    bool goto_pending = false;      ///< a GOTO / EXIT /B left the statement
    bool batch_abort = false;       ///< a fatal error ends every batch frame
    struct Chain {
        BatchFrame frame;
    };
    std::optional<Chain> chain;     ///< a batch started without CALL
    Str start_title;
    u32 random_state = 0;
    u16 start_colors = 0;
    bool have_start_colors = false;
    int pipe_depth = 0;

    // ---- phase 1 (cmd_expand.cpp) -------------------------------------------
    /// Percent-expand one physical line. In a batch frame the batch rules
    /// apply (parameters, %% -> %, undefined variables vanish); otherwise
    /// the command-line rules (undefined %VAR% is kept). nullopt with
    /// @p error for the fatal path-operator / substitution errors.
    std::optional<Str> percent_expand(const Str& line, bool batch, SyntaxError& error);
    /// A variable's value including the dynamic ones (%CD%, %DATE%, ...).
    std::optional<Str> variable(const Str& name);
    /// The :~ / := modifier applied to @p value; nullopt when the modifier
    /// text is not valid.
    std::optional<Str> apply_modifier(const Str& value, const Str& modifier);
    /// %~<mods>n / %%~<mods>x: the path modifiers of Learn "Using batch
    /// parameters" applied to @p value.
    Str path_modifiers(const Str& mods, const Str& value);
    /// Phase 4: FOR variables in @p text.
    Str for_substitute(const Str& text);
    /// Phase 5: !VAR! expansion and caret removal (only when @p text holds
    /// a '!').
    Str delayed_expand(const Str& text);
    /// Phase 4 + 5 on one string of the command being run.
    Str late_expand(const Str& text);
    /// The batch parameter list of a CALL / invocation (cmd's tokenizer:
    /// delimiters separate, quotes group and are kept).
    std::vector<Str> split_args(const Str& text);

    // ---- phase 2 (cmd_parse.cpp) ---------------------------------------------
    /// Where the parser reads further physical lines from.
    struct LineSource {
        virtual ~LineSource() = default;
        /// The next physical line, phase-1 expanded, with its '\n'
        /// terminator; nullopt at the end of input.
        virtual std::optional<Str> next(bool continuation) = 0;
        bool expand_failed = false;
        SyntaxError expand_error;
    };
    /// Parse one statement starting with @p first (a phase-1 expanded line
    /// with '\n'). nullptr with @p error.kind == Silent for a line with no
    /// command (empty, label, stray ')').
    NodePtr parse_statement(Str first, LineSource& source, SyntaxError& error, bool& empty);
    /// Render a parsed node as ECHO ON displays it.
    Str render(const Node& node, bool top = true);

    // ---- phases 3-7 (cmd_exec.cpp) --------------------------------------------
    /// Run @p node; returns its status. Applies the && || chaining.
    i32 execute(const NodePtr& node);
    i32 execute_simple(const Node& node);
    i32 execute_block(const Node& node);
    i32 execute_pipe(const Node& node);
    /// Echo a command about to run (phase 3) when ECHO is on.
    void echo_command(const Node& node);
    [[nodiscard]] bool echo_visible(const Node& node) const;
    /// Run one command text (command token + args) with its handles set.
    i32 run_command(const Str& command, const Str& args, const Node* origin);
    /// Run a command line as a statement (CALL's re-parse, /C, FOR /F).
    i32 run_line(const Str& text, bool batch_rules);
    /// The redirections of @p node applied to the handle table; restores on
    /// destruction.
    class Redirection;
    /// Run the external program / batch file @p command.
    i32 run_external(const Str& command, const Str& args, bool call);
    /// Find an executable along the current directory and PATH with
    /// PATHEXT: the full path, or empty. @p path_missing is set when the
    /// name has a directory that does not exist.
    Str search_command(const Str& name, bool& path_missing);
    /// Start a child process with the current handles; returns its exit code
    /// (waiting) or 0.
    i32 spawn(const Str& application, const Str& command_line, bool wait, u32* error);
    /// Run @p text in a child cmd.exe with its stdout read into @p output
    /// (FOR /F 'command').
    bool capture(const Str& text, std::vector<u8>& output);
    Str interpreter_path();

    // ---- batch files (cmd_batch.cpp) ---------------------------------------------
    i32 run_batch(const Str& path, const std::vector<Str>& args, bool call);
    void run_frames(usize depth);
    bool read_physical_line(BatchFrame& frame, Str& line);
    bool goto_label(const Str& label);
    void end_frame_locals(usize frame_depth);
    void restore_scope(const LocalScope& scope);
    /// The position after the label line ":name", searched from @p from to
    /// the end and then from the start (GOTO / CALL).
    std::optional<usize> find_label(const std::vector<u8>& bytes, usize from, const Str& name);
    void fatal(const SyntaxError& error);
    i32 call_label(const Str& label, const Str& args);

    // ---- interactive / startup (cmd_main.cpp) ---------------------------------------
    void run_interactive(bool after_command = false);
    Str prompt_text();
    void banner();
    Str version_string();
    void autorun();

    // ---- built-ins (cmd_builtins*.cpp) ----------------------------------------------
    using Builtin = i32 (Interpreter::*)(const Str& args, const Str& name);
    struct BuiltinEntry {
        const char* name;
        Builtin fn;
        bool needs_extensions;
    };
    [[nodiscard]] const BuiltinEntry* find_builtin(const Str& token) const;
    /// Every built-in, terminated by a null name (longest names first where
    /// one is a prefix of another).
    static const BuiltinEntry* builtin_table();
    /// Split a command text into its name token and the rest.
    void split_command(const Str& text, Str& token, Str& rest) const;

    i32 bi_echo(const Str& args, const Str& name);
    i32 bi_rem(const Str& args, const Str& name);
    i32 bi_set(const Str& args, const Str& name);
    i32 bi_setlocal(const Str& args, const Str& name);
    i32 bi_endlocal(const Str& args, const Str& name);
    i32 bi_call(const Str& args, const Str& name);
    i32 bi_goto(const Str& args, const Str& name);
    i32 bi_exit(const Str& args, const Str& name);
    i32 bi_shift(const Str& args, const Str& name);
    i32 bi_cd(const Str& args, const Str& name);
    i32 bi_pushd(const Str& args, const Str& name);
    i32 bi_popd(const Str& args, const Str& name);
    i32 bi_md(const Str& args, const Str& name);
    i32 bi_rd(const Str& args, const Str& name);
    i32 bi_del(const Str& args, const Str& name);
    i32 bi_ren(const Str& args, const Str& name);
    i32 bi_move(const Str& args, const Str& name);
    i32 bi_copy(const Str& args, const Str& name);
    i32 bi_type(const Str& args, const Str& name);
    i32 bi_dir(const Str& args, const Str& name);
    i32 bi_mklink(const Str& args, const Str& name);
    i32 bi_ver(const Str& args, const Str& name);
    i32 bi_vol(const Str& args, const Str& name);
    i32 bi_cls(const Str& args, const Str& name);
    i32 bi_title(const Str& args, const Str& name);
    i32 bi_pause(const Str& args, const Str& name);
    i32 bi_path(const Str& args, const Str& name);
    i32 bi_prompt(const Str& args, const Str& name);
    i32 bi_verify(const Str& args, const Str& name);
    i32 bi_break(const Str& args, const Str& name);
    i32 bi_color(const Str& args, const Str& name);
    i32 bi_date(const Str& args, const Str& name);
    i32 bi_time(const Str& args, const Str& name);
    i32 bi_start(const Str& args, const Str& name);
    i32 bi_assoc(const Str& args, const Str& name);
    i32 bi_ftype(const Str& args, const Str& name);

    // IF / FOR (cmd_control.cpp).
    i32 execute_if(const Node& node);
    i32 execute_for(const Node& node);
    i32 run_for_body(const Node& node, const Str& value);
    i32 execute_for_f(const Node& node, const Str& set);
    /// IF's string/number comparison.
    bool compare(const Str& op, const Str& a, const Str& b, bool icase);

    // SET /A (cmd_arith.cpp): the value, or the error message id.
    struct ArithResult {
        bool ok = true;
        i32 value = 0;
        u32 error = 0;   ///< errorlevel / message selector on failure
    };
    ArithResult arithmetic(const Str& expression);

    // Helpers shared by the built-ins.
    /// The switches and the other words of an argument text (quotes kept).
    std::vector<Str> words(const Str& args);
    /// "The syntax of the command is incorrect." on stderr.
    void syntax_incorrect();
    /// The usage text cmd prints for @p name (Vitreo's own wording).
    void usage(const Str& name, bool to_stderr);
    /// One-time "[vitreo] UNIMPLEMENTED cmd.exe: <what>" on stderr.
    void unimplemented(const char* what);
    /// GetFullPathNameW, or @p path when it fails.
    Str full(const Str& path);
    /// %DATE% / %TIME% / DIR's timestamp texts in the user locale.
    Str date_text(const SystemTime& t, bool with_day);
    Str time_text(const SystemTime& t, bool seconds);
    /// The attribute string of %~a (11 characters).
    Str attribute_string(u32 attributes);

    /// FOR / pipe children get the command with FOR variables substituted.
    Str render_substituted(const Node& node);
    /// Read one line from standard input (console line input, or bytes up
    /// to '\n' decoded with the console input code page); nullopt at EOF.
    std::optional<Str> read_stdin_line();

    std::map<u64, bool> console_cache_;
    bool call_mode_ = false;        ///< CALL is running its command
    bool redirect_failed_ = false;
    Str pending_all_args_;          ///< %* of the batch file being started
    Handle handles_[10] = {};
    bool unimplemented_logged_ = false;
    std::vector<std::string> unimplemented_seen_;
};

/// A redirection as ECHO shows it ("1>nul", "2>&1").
Str render_redirect_text(const Redirect& r);

/// An exit code as cmd stores it: the 32-bit pattern, signed.
inline i32 as_status(u32 code) { return static_cast<i32>(code); }

}  // namespace vitreo::winapi::sysprog::cmd
