// SPDX-License-Identifier: LGPL-2.1-only
//
// cmd.exe phase 2 (parsing) and phase 3's rendering of a parsed command.
// Rules measured by tools/oracle_probe/cmd (special, continuation, echo_on,
// echo_on2, redirect, if_err*, paren_err, amp_err, pipe_err, redir_err).

#include "winapi/system/sysprog/cmd/cmd_interp.hpp"

namespace vitreo::winapi::sysprog::cmd {

namespace {

class Parser {
public:
    Parser(Interpreter& in, Interpreter::LineSource& source, SyntaxError& error, Str first)
        : in_(in), src_(source), error_(error), buf_(std::move(first)) {}

    NodePtr statement() {
        NodePtr node = sequence(true);
        if (failed_) return nullptr;
        // Anything left on the line that no rule consumed.
        skip_blanks();
        if (peek() != 0 && peek() != u'\n') {
            if (peek() == u')' && depth_ == 0) {
                // A stray ')' after a complete command ends the line.
                return node;
            }
            unexpected(word_at(pos_));
            return nullptr;
        }
        return node;
    }
    [[nodiscard]] bool failed() const { return failed_; }

private:
    // -- input -------------------------------------------------------------
    [[nodiscard]] char16_t peek(usize ahead = 0) const {
        return pos_ + ahead < buf_.size() ? buf_[pos_ + ahead] : 0;
    }
    /// Append the next physical line; false at the end of input.
    bool more(bool continuation) {
        if (src_.expand_failed) return false;
        auto line = src_.next(continuation);
        if (!line) {
            if (src_.expand_failed) {
                error_ = src_.expand_error;
                failed_ = true;
            }
            return false;
        }
        buf_ += *line;
        return true;
    }
    void skip_blanks() {
        while (is_blank(peek())) ++pos_;
    }
    void skip_delims() {
        while (peek() != 0 && is_delim(peek())) ++pos_;
    }
    /// The text of the word starting at @p at (for "x was unexpected").
    [[nodiscard]] Str word_at(usize at) const {
        Str w;
        if (at < buf_.size() && (buf_[at] == u'&' || buf_[at] == u'|')) {
            w.push_back(buf_[at]);
            if (at + 1 < buf_.size() && buf_[at + 1] == buf_[at]) w.push_back(buf_[at]);
            return w;
        }
        while (at < buf_.size() && !is_delim(buf_[at]) && buf_[at] != u'\n' && buf_[at] != u'&' &&
               buf_[at] != u'|' && buf_[at] != u'<' && buf_[at] != u'>' && buf_[at] != u'(' && buf_[at] != u')') {
            w.push_back(buf_[at++]);
        }
        return w;
    }
    void unexpected(const Str& token) {
        if (failed_) return;
        failed_ = true;
        error_.kind = SyntaxError::Kind::Unexpected;
        error_.token = token;
    }
    void incorrect() {
        if (failed_) return;
        failed_ = true;
        error_.kind = SyntaxError::Kind::Incorrect;
    }
    void silent() {
        if (failed_) return;
        failed_ = true;
        error_.kind = SyntaxError::Kind::Silent;
    }
    /// Skip the rest of the physical line (labels, a stray ')').
    void skip_line() {
        while (peek() != 0 && peek() != u'\n') ++pos_;
    }
    /// The keyword at the current position, case-insensitive, followed by a
    /// delimiter / end / one of @p also.
    [[nodiscard]] bool keyword(const char* kw, const char16_t* also = u"") const {
        usize i = 0;
        for (; kw[i] != 0; ++i) {
            if (upper(peek(i)) != upper(static_cast<char16_t>(kw[i]))) return false;
        }
        const char16_t after = peek(i);
        if (after == 0 || after == u'\n' || is_delim(after)) return true;
        for (const char16_t* a = also; *a != 0; ++a)
            if (after == *a) return true;
        return false;
    }
    void consume(usize n) { pos_ += n; }

    // -- grammar ---------------------------------------------------------------
    NodePtr sequence(bool allow_newline) {
        NodePtr left = and_or(nullptr);
        if (failed_) return nullptr;
        return continue_sequence(left, allow_newline);
    }

    /// The '&' / newline-in-block loop with @p left already parsed.
    NodePtr continue_sequence(NodePtr left, bool allow_newline) {
        for (;;) {
            if (failed_) return nullptr;
            skip_blanks();
            const char16_t c = peek();
            if (c == u'&' && peek(1) != u'&') {
                consume(1);
                NodePtr right = and_or(nullptr);
                if (failed_) return nullptr;
                if (right == nullptr) continue;
                left = left == nullptr ? right : binary(Node::Type::Seq, left, right);
                continue;
            }
            if (c == u'\n' && depth_ > 0 && allow_newline) {
                consume(1);
                // The next non-empty line of the block.
                for (;;) {
                    skip_delims();
                    if (peek() == u'\n') {
                        consume(1);
                        continue;
                    }
                    if (peek() == 0) {
                        if (!more(false)) {
                            silent();
                            return nullptr;
                        }
                        continue;
                    }
                    break;
                }
                if (peek() == u')') return left;
                NodePtr right = and_or(nullptr);
                if (failed_) return nullptr;
                if (right == nullptr) continue;
                left = left == nullptr ? right : binary(Node::Type::Newline, left, right);
                continue;
            }
            return left;
        }
    }

    NodePtr and_or(NodePtr first) {
        NodePtr left = first != nullptr ? first : pipeline(nullptr);
        if (failed_) return nullptr;
        return continue_and_or(left);
    }

    NodePtr continue_and_or(NodePtr left) {
        for (;;) {
            if (failed_ || left == nullptr) return left;
            skip_blanks();
            const bool and_op = peek() == u'&' && peek(1) == u'&';
            const bool or_op = peek() == u'|' && peek(1) == u'|';
            if (!and_op && !or_op) return left;
            consume(2);
            NodePtr right = pipeline(nullptr);
            if (failed_) return nullptr;
            if (right == nullptr) {
                incorrect();
                return nullptr;
            }
            left = binary(and_op ? Node::Type::And : Node::Type::Or, left, right);
        }
    }

    NodePtr pipeline(NodePtr first) {
        NodePtr left = first != nullptr ? first : command();
        if (failed_) return nullptr;
        return continue_pipeline(left);
    }

    NodePtr continue_pipeline(NodePtr left) {
        for (;;) {
            if (failed_ || left == nullptr) return left;
            skip_blanks();
            if (!(peek() == u'|' && peek(1) != u'|')) return left;
            consume(1);
            NodePtr right = command();
            if (failed_) return nullptr;
            if (right == nullptr) {
                incorrect();
                return nullptr;
            }
            left = binary(Node::Type::Pipe, left, right);
        }
    }

    /// The rest of an IF / FOR body or ELSE branch: the command already
    /// parsed and the operators that follow it on the line.
    NodePtr body_chain(NodePtr first) {
        NodePtr n = continue_pipeline(first);
        n = continue_and_or(n);
        return continue_sequence(n, false);
    }

    static NodePtr binary(Node::Type type, NodePtr l, NodePtr r) {
        auto n = std::make_shared<Node>();
        n->type = type;
        n->left = std::move(l);
        n->right = std::move(r);
        return n;
    }

    NodePtr command() {
        skip_delims();
        bool quiet = false;
        while (peek() == u'@') {
            quiet = true;
            consume(1);
            skip_delims();
        }
        const char16_t c = peek();
        if (c == 0 || c == u'\n') return nullptr;
        if (c == u'&' || c == u'|') {
            unexpected(word_at(pos_));
            return nullptr;
        }
        if (c == u')') {
            if (depth_ > 0) return nullptr;
            skip_line();  // a stray ')' and the rest of its line are ignored
            return nullptr;
        }
        if (c == u':') {
            skip_line();  // a label
            return nullptr;
        }
        NodePtr node;
        if (c == u'(') node = block();
        else if (keyword("if")) node = if_command();
        else if (keyword("for")) node = for_command();
        else if (keyword("rem", u":()")) node = rem_command();
        else node = simple();
        if (node != nullptr) node->quiet = quiet || node->quiet;
        return node;
    }

    NodePtr rem_command() {
        auto n = std::make_shared<Node>();
        n->is_rem = true;
        n->command = buf_.substr(pos_, 3);
        consume(3);
        const usize start = pos_;
        while (peek() != 0 && peek() != u'\n') {
            if (peek() == u'^' && peek(1) == u'\n') {
                // REM continues onto the next line like any command.
                buf_.erase(pos_, 2);
                if (!more(true)) break;
                continue;
            }
            ++pos_;
        }
        n->args = buf_.substr(start, pos_ - start);
        return n;
    }

    NodePtr block() {
        consume(1);  // '('
        ++depth_;
        auto n = std::make_shared<Node>();
        n->type = Node::Type::Block;
        // Leading empty lines of the block.
        for (;;) {
            skip_delims();
            if (peek() == u'\n') {
                consume(1);
                if (peek() == 0 && !more(false)) {
                    silent();
                    return nullptr;
                }
                continue;
            }
            if (peek() == 0) {
                if (!more(false)) {
                    silent();
                    return nullptr;
                }
                continue;
            }
            break;
        }
        n->left = sequence(true);
        if (failed_) return nullptr;
        skip_delims();
        if (peek() != u')') {
            if (peek() == 0 || peek() == u'\n') {
                silent();
                return nullptr;
            }
            unexpected(word_at(pos_));
            return nullptr;
        }
        consume(1);
        --depth_;
        // Redirections after the block.
        for (;;) {
            skip_blanks();
            if (!redirect_here()) break;
            if (!redirection(n->redirects)) return nullptr;
        }
        return n;
    }

    [[nodiscard]] bool redirect_here() const {
        const char16_t c = peek();
        if (c == u'<' || c == u'>') return true;
        return c >= u'0' && c <= u'9' && (peek(1) == u'<' || peek(1) == u'>');
    }

    /// One redirection at the current position.
    bool redirection(std::vector<Redirect>& out) {
        Redirect r;
        if (peek() >= u'0' && peek() <= u'9') {
            r.handle = peek() - u'0';
            consume(1);
        } else {
            r.handle = peek() == u'<' ? 0 : 1;
        }
        if (peek() == u'<') {
            r.kind = Redirect::Kind::In;
            consume(1);
        } else {
            consume(1);
            if (peek() == u'>') {
                r.kind = Redirect::Kind::Append;
                consume(1);
            }
        }
        if (peek() == u'&') {
            consume(1);
            if (peek() >= u'0' && peek() <= u'9') {
                r.dup = peek() - u'0';
                consume(1);
                out.push_back(r);
                return true;
            }
            incorrect();
            return false;
        }
        skip_blanks();
        bool quoted = false;
        for (;;) {
            const char16_t c = peek();
            if (c == 0 || c == u'\n') break;
            if (quoted) {
                r.target.push_back(c);
                consume(1);
                if (c == u'"') quoted = false;
                continue;
            }
            if (c == u'"') {
                quoted = true;
                r.target.push_back(c);
                consume(1);
                continue;
            }
            if (c == u'^') {
                consume(1);
                if (peek() == u'\n') {
                    buf_.erase(pos_, 1);
                    if (!more(true)) break;
                }
                if (peek() != 0) {
                    r.target.push_back(peek());
                    consume(1);
                }
                continue;
            }
            if (is_blank(c) || c == u'&' || c == u'|' || c == u'<' || c == u'>' || (c == u')' && depth_ > 0)) break;
            r.target.push_back(c);
            consume(1);
        }
        if (r.target.empty()) {
            incorrect();
            return false;
        }
        out.push_back(r);
        return true;
    }

    NodePtr simple() {
        auto n = std::make_shared<Node>();
        Str text;
        Str pending;          // blanks after a redirection target
        bool after_redirect = false;
        bool quoted = false;
        for (;;) {
            const char16_t c = peek();
            if (c == 0) break;
            if (c == u'\n') break;
            if (quoted) {
                text.push_back(c);
                consume(1);
                if (c == u'"') quoted = false;
                continue;
            }
            if (c == u'^') {
                consume(1);
                if (peek() == u'\n') {
                    // Line continuation: the next line's first character is
                    // taken literally (a lone line end included).
                    buf_.erase(pos_, 1);
                    if (!more(true)) break;
                    if (peek() == u'\n') {
                        text += pending;
                        pending.clear();
                        after_redirect = false;
                        text.push_back(u'\n');
                        consume(1);
                        if (!more(true)) break;
                        continue;
                    }
                }
                if (peek() == 0) break;
                text += pending;
                pending.clear();
                after_redirect = false;
                text.push_back(peek());
                consume(1);
                continue;
            }
            if (c == u'"') {
                text += pending;
                pending.clear();
                after_redirect = false;
                quoted = true;
                text.push_back(c);
                consume(1);
                continue;
            }
            if (c == u'&' || c == u'|' || (c == u')' && depth_ > 0)) {
                // Blanks after a redirection target stay when an operator
                // follows (redirect probe: "echo y > f & ..." writes "y  ").
                text += pending;
                pending.clear();
                break;
            }
            const bool handle_digit = c >= u'0' && c <= u'9' && (peek(1) == u'<' || peek(1) == u'>') &&
                                      (text.empty() || is_delim(text.back()) || !pending.empty() || after_redirect);
            if (c == u'<' || c == u'>' || handle_digit) {
                if (!redirection(n->redirects)) return nullptr;
                pending.clear();
                after_redirect = true;
                continue;
            }
            if (is_blank(c) && after_redirect) {
                pending.push_back(c);
                consume(1);
                continue;
            }
            text += pending;
            pending.clear();
            after_redirect = false;
            text.push_back(c);
            consume(1);
        }
        // Split the command token (for rendering; it is split again after
        // the late expansions).
        in_.split_command(text, n->command, n->args);
        if (n->command.empty() && n->args.empty() && n->redirects.empty()) return nullptr;
        return n;
    }

    /// One IF / FOR operand token: delimiters end it, quotes group.
    Str operand(bool stop_at_eq) {
        Str w;
        bool quoted = false;
        for (;;) {
            const char16_t c = peek();
            if (c == 0 || c == u'\n') break;
            if (quoted) {
                w.push_back(c);
                consume(1);
                if (c == u'"') quoted = false;
                continue;
            }
            if (c == u'"') {
                quoted = true;
                w.push_back(c);
                consume(1);
                continue;
            }
            if (c == u'^') {
                consume(1);
                if (peek() != 0 && peek() != u'\n') {
                    w.push_back(peek());
                    consume(1);
                }
                continue;
            }
            if (stop_at_eq && c == u'=' && peek(1) == u'=') break;
            if (is_delim(c) || c == u'&' || c == u'|' || c == u'<' || c == u'>' || c == u'(' || c == u')') break;
            w.push_back(c);
            consume(1);
        }
        return w;
    }

    NodePtr if_command() {
        consume(2);
        auto n = std::make_shared<Node>();
        n->type = Node::Type::If;
        for (;;) {
            skip_delims();
            if (keyword("/i")) {
                n->if_icase = true;
                consume(2);
                continue;
            }
            if (keyword("not")) {
                n->if_not = true;
                consume(3);
                continue;
            }
            break;
        }
        if (peek() == 0 || peek() == u'\n') {
            incorrect();
            return nullptr;
        }
        const auto single = [&](Node::Cond cond, usize len) -> bool {
            consume(len);
            skip_delims();
            n->cond = cond;
            n->lhs = operand(false);
            if (n->lhs.empty()) {
                incorrect();
                return false;
            }
            return true;
        };
        if (keyword("errorlevel")) {
            if (!single(Node::Cond::Errorlevel, 10)) return nullptr;
        } else if (keyword("exist")) {
            if (!single(Node::Cond::Exist, 5)) return nullptr;
        } else if (keyword("defined") && in_.extensions) {
            if (!single(Node::Cond::Defined, 7)) return nullptr;
        } else if (keyword("cmdextversion") && in_.extensions) {
            if (!single(Node::Cond::CmdExtVersion, 13)) return nullptr;
        } else {
            n->cond = Node::Cond::Compare;
            n->lhs = operand(true);
            skip_blanks();
            if (peek() == u'=' && peek(1) == u'=') {
                n->op = S("==");
                consume(2);
            } else {
                const usize at = pos_;
                const Str w = operand(false);
                static const char* kOps[] = {"EQU", "NEQ", "LSS", "LEQ", "GTR", "GEQ"};
                bool ok = false;
                if (in_.extensions)
                    for (const char* op : kOps)
                        if (iequals(w, S(op))) ok = true;
                if (!ok) {
                    if (w.empty() && (peek() == 0 || peek() == u'\n')) incorrect();
                    else unexpected(w.empty() ? word_at(at) : w);
                    return nullptr;
                }
                n->op = to_upper(w);
            }
            skip_delims();
            n->rhs = operand(false);
            if (n->rhs.empty()) {
                incorrect();
                return nullptr;
            }
        }
        skip_delims();
        NodePtr then = command();
        if (failed_) return nullptr;
        if (then == nullptr) {
            incorrect();
            return nullptr;
        }
        if (then->type == Node::Type::Block) {
            skip_delims();
            if (keyword("else", u"(")) {
                consume(4);
                skip_delims();
                NodePtr other = command();
                if (failed_) return nullptr;
                if (other == nullptr) {
                    incorrect();
                    return nullptr;
                }
                n->left = then;
                n->right = body_chain(other);
                n->has_else = true;
                return failed_ ? nullptr : n;
            }
        }
        n->left = body_chain(then);
        return failed_ ? nullptr : n;
    }

    NodePtr for_command() {
        consume(3);
        auto n = std::make_shared<Node>();
        n->type = Node::Type::For;
        for (;;) {
            skip_delims();
            if (peek() != u'/' || !in_.extensions) break;
            const char16_t sw = upper(peek(1));
            if ((sw == u'D' || sw == u'R' || sw == u'L' || sw == u'F') && (is_delim(peek(2)) || peek(2) == u'"')) {
                consume(2);
                // /D /R together: the walk of /R listing directories.
                if (n->for_kind == u'D' && sw == u'R') n->for_kind = u'X';
                else if (n->for_kind == u'R' && sw == u'D') n->for_kind = u'X';
                else n->for_kind = sw;
                skip_delims();
                if (sw == u'R' && peek() != u'%' && peek() != u'/') n->for_root = operand(false);
                if (sw == u'F' && peek() == u'"') n->for_options = operand(false);
                continue;
            }
            unexpected(word_at(pos_));
            return nullptr;
        }
        if (peek() != u'%') {
            unexpected(word_at(pos_));
            return nullptr;
        }
        consume(1);
        if (peek() == 0 || peek() == u'\n') {
            incorrect();
            return nullptr;
        }
        n->for_var = Str(1, peek());
        consume(1);
        if (!is_delim(peek())) {
            unexpected(Str(1, u'%') + n->for_var + word_at(pos_));
            return nullptr;
        }
        skip_delims();
        if (!keyword("in", u"(")) {
            if (peek() == 0 || peek() == u'\n') incorrect();
            else unexpected(word_at(pos_));
            return nullptr;
        }
        consume(2);
        skip_delims();
        if (peek() != u'(') {
            if (peek() == 0 || peek() == u'\n') incorrect();
            else unexpected(word_at(pos_));
            return nullptr;
        }
        consume(1);
        bool quoted = false;
        for (;;) {
            const char16_t c = peek();
            if (c == 0) {
                if (!more(false)) {
                    incorrect();
                    return nullptr;
                }
                continue;
            }
            if (c == u'\n') {
                n->for_set.push_back(u' ');
                consume(1);
                continue;
            }
            if (c == u'"') quoted = !quoted;
            if (c == u'^' && !quoted) {
                consume(1);
                if (peek() != 0 && peek() != u'\n') {
                    n->for_set.push_back(peek());
                    consume(1);
                }
                continue;
            }
            if (c == u')' && !quoted) {
                consume(1);
                break;
            }
            n->for_set.push_back(c);
            consume(1);
        }
        skip_delims();
        if (!keyword("do", u"(")) {
            if (peek() == 0 || peek() == u'\n') incorrect();
            else unexpected(word_at(pos_));
            return nullptr;
        }
        consume(2);
        skip_delims();
        NodePtr body = command();
        if (failed_) return nullptr;
        if (body == nullptr) {
            incorrect();
            return nullptr;
        }
        n->left = body_chain(body);
        return failed_ ? nullptr : n;
    }

    Interpreter& in_;
    Interpreter::LineSource& src_;
    SyntaxError& error_;
    Str buf_;
    usize pos_ = 0;
    int depth_ = 0;
    bool failed_ = false;
};

}  // namespace

Str render_redirect_text(const Redirect& r) {
    Str s = to_str(r.handle);
    s += r.kind == Redirect::Kind::In ? S("<") : r.kind == Redirect::Kind::Append ? S(">>") : S(">");
    if (r.dup >= 0) s += u"&" + to_str(r.dup);
    else s += r.target;
    return s;
}

namespace {

/// FOR's set as ECHO shows it: its items joined by one space.
Str render_set(Interpreter& in, const Str& set) {
    Str out;
    for (const Str& item : in.split_args(set)) {
        if (!out.empty()) out.push_back(u' ');
        out += item;
    }
    return out;
}

}  // namespace

NodePtr Interpreter::parse_statement(Str first, LineSource& source, SyntaxError& error, bool& empty) {
    empty = false;
    Parser p(*this, source, error, std::move(first));
    NodePtr node = p.statement();
    if (p.failed()) return nullptr;
    if (node == nullptr) empty = true;
    return node;
}

void Interpreter::split_command(const Str& text, Str& token, Str& rest) const {
    usize i = 0;
    while (i < text.size() && is_delim(text[i])) ++i;
    // A built-in name followed by a character that cannot continue a name
    // (echo. echo( cd.. dir/w).
    for (const BuiltinEntry* b = builtin_table(); b->name != nullptr; ++b) {
        const usize len = std::char_traits<char>::length(b->name);
        if (i + len > text.size()) continue;
        bool match = true;
        for (usize k = 0; k < len && match; ++k)
            match = upper(text[i + k]) == upper(static_cast<char16_t>(b->name[k]));
        if (!match) continue;
        const char16_t after = i + len < text.size() ? text[i + len] : 0;
        if (after == 0 || is_delim(after) || after == u'.' || after == u'(' || after == u'/' || after == u'\\' ||
            after == u':' || after == u'+' || after == u'[' || after == u']' || after == u'"' || after == u'\n') {
            token = text.substr(i, len);
            rest = text.substr(i + len);
            return;
        }
    }
    usize j = i < text.size() && text[i] == u'/' ? i + 1 : i;
    bool quoted = false;
    while (j < text.size()) {
        const char16_t c = text[j];
        if (c == u'"') quoted = !quoted;
        else if (!quoted && (is_delim(c) || c == u'/')) break;
        ++j;
    }
    token = text.substr(i, j - i);
    rest = text.substr(j);
}

Str Interpreter::render(const Node& node, bool top) {
    (void)top;
    Str s;
    switch (node.type) {
        case Node::Type::Simple: {
            s = node.command + node.args;
            if (!node.args.empty() || !node.redirects.empty()) s.push_back(u' ');
            for (const Redirect& r : node.redirects) s += render_redirect_text(r) + u" ";
            return s;
        }
        case Node::Type::Block: {
            const bool lines = node.left != nullptr && node.left->type == Node::Type::Newline;
            s = lines ? S("(\r\n") : S("(");
            if (node.left) s += render(*node.left, false);
            s += lines ? S("\r\n) ") : S(") ");
            for (const Redirect& r : node.redirects) s += render_redirect_text(r) + u" ";
            return s;
        }
        case Node::Type::Seq:
            return render(*node.left, false) + u" & " + render(*node.right, false);
        case Node::Type::Newline:
            return render(*node.left, false) + u" \r\n " + render(*node.right, false);
        case Node::Type::And:
            return render(*node.left, false) + u" && " + render(*node.right, false);
        case Node::Type::Or:
            return render(*node.left, false) + u" || " + render(*node.right, false);
        case Node::Type::Pipe:
            return render(*node.left, false) + u" | " + render(*node.right, false);
        case Node::Type::If: {
            s = S("if ");
            if (node.if_icase) s += S("/I ");
            if (node.if_not) s += S("not ");
            switch (node.cond) {
                case Node::Cond::Compare: s += node.lhs + u" " + node.op + u" " + node.rhs; break;
                case Node::Cond::Errorlevel: s += S("errorlevel ") + node.lhs; break;
                case Node::Cond::Exist: s += S("exist ") + node.lhs; break;
                case Node::Cond::Defined: s += S("defined ") + node.lhs; break;
                case Node::Cond::CmdExtVersion: s += S("cmdextversion ") + node.lhs; break;
            }
            s += u" " + render(*node.left, false);
            if (node.has_else && node.right) s += S(" else ") + render(*node.right, false);
            return s;
        }
        case Node::Type::For: {
            s = S("for ");
            switch (node.for_kind) {
                case u'D': s += S("/ "); break;  // cmd.exe's own rendering of /D
                case u'X': s += S("/R "); break;
                case u'R': s += S("/R "); break;
                case u'L': s += S("/L "); break;
                case u'F': s += S("/F "); break;
                default: break;
            }
            if (node.for_kind == u'F' && !node.for_options.empty()) s += node.for_options + u" ";
            if ((node.for_kind == u'R' || node.for_kind == u'X') && !node.for_root.empty()) s += node.for_root + u" ";
            s += u"%" + node.for_var + S(" in (") + render_set(*this, node.for_set) + S(") do ") + render(*node.left, false);
            return s;
        }
    }
    return s;
}

}  // namespace vitreo::winapi::sysprog::cmd
