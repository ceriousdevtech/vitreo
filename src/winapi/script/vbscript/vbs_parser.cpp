// SPDX-License-Identifier: LGPL-2.1-only
/// @file vbs_parser.cpp
/// @brief VBScript lexer and recursive-descent parser (vbs_parser.hpp).
///
/// Precedence, measured with cscript (literals.vbs, numfmt.vbs): Imp < Eqv
/// < Xor < Or < And < Not < comparisons (= <> < > <= >= Is, left to right)
/// < & < + - < Mod < \ < * / < unary - + < ^ (left to right; -x^2 is
/// (-x)^2, 2^-x is allowed) < member access and calls.

#include "winapi/script/vbscript/vbs_parser.hpp"
#include "winapi/script/vbscript/vbs_convert.hpp"

#include <cmath>
#include <unordered_map>
#include <unordered_set>

namespace vitreo::winapi::vbscript {

namespace {

enum class Kw : u8 {
    None, And, ByRef, ByVal, Call, Case, Class, Const, Default, Dim, Do, Each, Else, ElseIf, Empty, End,
    Eqv, Erase, Error, Exit, Explicit, False, For, Function, Get, GoTo, If, Imp, In, Is, Let, Loop, Me,
    Mod, New, Next, Not, Nothing, Null, On, Option, Or, Preserve, Private, Property, Public, ReDim, Resume,
    Select, Set, Step, Stop, Sub, Then, To, True, Until, Wend, While, With, Xor,
};

/// Words that can never be variable names (the contextual ones -- Default,
/// Error, Explicit, Get, Let, Property, Step, Resume -- can).
[[nodiscard]] bool reserved(Kw k) {
    switch (k) {
    case Kw::Default: case Kw::Error: case Kw::Explicit: case Kw::Get: case Kw::Let: case Kw::Property:
    case Kw::Step: case Kw::Resume: case Kw::None:
        return false;
    default:
        return true;
    }
}

const std::unordered_map<std::u16string, Kw>& keywords() {
    static const std::unordered_map<std::u16string, Kw> map = {
        {u"and", Kw::And}, {u"byref", Kw::ByRef}, {u"byval", Kw::ByVal}, {u"call", Kw::Call},
        {u"case", Kw::Case}, {u"class", Kw::Class}, {u"const", Kw::Const}, {u"default", Kw::Default},
        {u"dim", Kw::Dim}, {u"do", Kw::Do}, {u"each", Kw::Each}, {u"else", Kw::Else},
        {u"elseif", Kw::ElseIf}, {u"empty", Kw::Empty}, {u"end", Kw::End}, {u"eqv", Kw::Eqv},
        {u"erase", Kw::Erase}, {u"error", Kw::Error}, {u"exit", Kw::Exit}, {u"explicit", Kw::Explicit},
        {u"false", Kw::False}, {u"for", Kw::For}, {u"function", Kw::Function}, {u"get", Kw::Get},
        {u"goto", Kw::GoTo}, {u"if", Kw::If}, {u"imp", Kw::Imp}, {u"in", Kw::In}, {u"is", Kw::Is},
        {u"let", Kw::Let}, {u"loop", Kw::Loop}, {u"me", Kw::Me}, {u"mod", Kw::Mod}, {u"new", Kw::New},
        {u"next", Kw::Next}, {u"not", Kw::Not}, {u"nothing", Kw::Nothing}, {u"null", Kw::Null},
        {u"on", Kw::On}, {u"option", Kw::Option}, {u"or", Kw::Or}, {u"preserve", Kw::Preserve},
        {u"private", Kw::Private}, {u"property", Kw::Property}, {u"public", Kw::Public},
        {u"redim", Kw::ReDim}, {u"resume", Kw::Resume}, {u"select", Kw::Select}, {u"set", Kw::Set},
        {u"step", Kw::Step}, {u"stop", Kw::Stop}, {u"sub", Kw::Sub}, {u"then", Kw::Then}, {u"to", Kw::To},
        {u"true", Kw::True}, {u"until", Kw::Until}, {u"wend", Kw::Wend}, {u"while", Kw::While},
        {u"with", Kw::With}, {u"xor", Kw::Xor},
    };
    return map;
}

enum class Tk : u8 { Ident, Number, String, Date, Punct, Eos, Eof };

struct Token {
    Tk kind{Tk::Eof};
    u32 line{0}, column{0};
    std::u16string text;   ///< identifier as written / punctuation
    Kw kw{Kw::None};       ///< keyword (identifiers only)
    bool bracketed{false}; ///< [identifier]
    Value value;           ///< Number / String / Date
    char16_t eos{0};       ///< '\n' or ':'
    bool space_before{false};  ///< blank before it: " .x" starts a With member
};

constexpr u32 kMaxIdentifier = 255;

class Lexer {
public:
    Lexer(std::u16string_view src, u32 first_line) : s_(src), line_(first_line) {}

    std::vector<Token> run() {
        std::vector<Token> out;
        bool statement_start = true;
        for (;;) {
            const usize before = pos_;
            skip_blanks();
            const bool spaced = pos_ != before;
            if (pos_ >= s_.size()) {
                Token t;
                t.kind = Tk::Eof;
                t.line = line_;
                t.column = col();
                out.push_back(std::move(t));
                return out;
            }
            const char16_t c = s_[pos_];
            Token t;
            t.line = line_;
            t.column = col();
            t.space_before = spaced;
            if (c == u'\'') {
                skip_comment();
                continue;
            }
            if (c == u'\r' || c == u'\n') {
                if (c == u'\r' && pos_ + 1 < s_.size() && s_[pos_ + 1] == u'\n') ++pos_;
                ++pos_;
                t.kind = Tk::Eos;
                t.eos = u'\n';
                out.push_back(std::move(t));
                ++line_;
                line_start_ = pos_;
                statement_start = true;
                continue;
            }
            if (c == u':') {
                ++pos_;
                t.kind = Tk::Eos;
                t.eos = u':';
                out.push_back(std::move(t));
                statement_start = true;
                continue;
            }
            if (c == u'"') {
                lex_string(t);
            } else if (c == u'#') {
                lex_date(t);
            } else if (is_digit(c) || (c == u'.' && pos_ + 1 < s_.size() && is_digit(s_[pos_ + 1]) &&
                                       !after_word())) {
                lex_number(t);
            } else if (c == u'&' && pos_ + 1 < s_.size() &&
                       (s_[pos_ + 1] == u'h' || s_[pos_ + 1] == u'H' || s_[pos_ + 1] == u'o' ||
                        s_[pos_ + 1] == u'O' || is_digit(s_[pos_ + 1]))) {
                lex_radix(t);
            } else if (is_ident_start(c) || c == u'[') {
                lex_ident(t);
                if (t.kw == Kw::None && !t.bracketed && statement_start && iequals(t.text, u"rem")) {
                    skip_comment();
                    continue;
                }
            } else {
                lex_punct(t);
            }
            statement_start = false;
            out.push_back(std::move(t));
        }
    }

private:
    static bool is_digit(char16_t c) { return c >= u'0' && c <= u'9'; }
    static bool is_ident_start(char16_t c) {
        return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= 0xC0 && c != 0xD7 && c != 0xF7);
    }
    static bool is_ident_char(char16_t c) { return is_ident_start(c) || is_digit(c) || c == u'_'; }
    [[nodiscard]] u32 col() const { return static_cast<u32>(pos_ - line_start_ + 1); }
    [[noreturn]] void fail(i32 number, u32 column) const { throw compile_error(number, line_, column); }

    /// A '.' right after an identifier or ')' is member access, not a number.
    [[nodiscard]] bool after_word() const {
        if (pos_ == 0) return false;
        const char16_t p = s_[pos_ - 1];
        return is_ident_char(p) || p == u')' || p == u']';
    }

    void skip_blanks() {
        while (pos_ < s_.size()) {
            const char16_t c = s_[pos_];
            if (c == u' ' || c == u'\t' || c == 0xA0 || c == 0x0B || c == 0x0C || c == 0) {
                ++pos_;
                continue;
            }
            // Line continuation: " _" followed by the end of the line.
            if (c == u'_') {
                usize j = pos_ + 1;
                while (j < s_.size() && (s_[j] == u' ' || s_[j] == u'\t')) ++j;
                if (j < s_.size() && (s_[j] == u'\r' || s_[j] == u'\n')) {
                    if (s_[j] == u'\r' && j + 1 < s_.size() && s_[j + 1] == u'\n') ++j;
                    pos_ = j + 1;
                    ++line_;
                    line_start_ = pos_;
                    continue;
                }
                if (j >= s_.size()) {
                    pos_ = j;
                    continue;
                }
            }
            break;
        }
    }

    void skip_comment() {
        while (pos_ < s_.size() && s_[pos_] != u'\r' && s_[pos_] != u'\n') ++pos_;
    }

    void lex_string(Token& t) {
        const u32 start = col();
        (void)start;
        ++pos_;
        std::u16string text;
        for (;;) {
            if (pos_ >= s_.size() || s_[pos_] == u'\r' || s_[pos_] == u'\n') fail(cerr::UnterminatedString, col());
            const char16_t c = s_[pos_++];
            if (c == u'"') {
                if (pos_ < s_.size() && s_[pos_] == u'"') {
                    text.push_back(u'"');
                    ++pos_;
                    continue;
                }
                break;
            }
            text.push_back(c);
        }
        t.kind = Tk::String;
        t.value = Value::string(std::move(text));
        t.value.literal = true;
    }

    void lex_date(Token& t) {
        const u32 start = col();
        ++pos_;
        std::u16string text;
        while (pos_ < s_.size() && s_[pos_] != u'#' && s_[pos_] != u'\r' && s_[pos_] != u'\n') text.push_back(s_[pos_++]);
        if (pos_ >= s_.size() || s_[pos_] != u'#') fail(cerr::Syntax, start);
        ++pos_;
        auto d = parse_date(text, LocaleInfo::en_us());
        if (!d) fail(cerr::Syntax, start);
        t.kind = Tk::Date;
        t.value = Value::date(*d);
        t.value.literal = true;
    }

    void lex_number(Token& t) {
        const usize begin = pos_;
        bool real = false;
        while (pos_ < s_.size() && is_digit(s_[pos_])) ++pos_;
        if (pos_ < s_.size() && s_[pos_] == u'.') {
            real = true;
            ++pos_;
            while (pos_ < s_.size() && is_digit(s_[pos_])) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == u'e' || s_[pos_] == u'E')) {
            usize j = pos_ + 1;
            if (j < s_.size() && (s_[j] == u'+' || s_[j] == u'-')) ++j;
            if (j < s_.size() && is_digit(s_[j])) {
                real = true;
                pos_ = j;
                while (pos_ < s_.size() && is_digit(s_[pos_])) ++pos_;
            }
        }
        std::string text;
        for (usize k = begin; k < pos_; ++k) text.push_back(static_cast<char>(s_[k]));
        const double d = std::strtod(text.c_str(), nullptr);
        if (!std::isfinite(d)) fail(cerr::InvalidNumber, col());
        t.kind = Tk::Number;
        if (!real && d <= 32767) t.value = Value::i2(static_cast<i16>(d));
        else if (!real && d <= 2147483647.0) t.value = Value::i4(static_cast<i32>(d));
        else t.value = Value::r8(d);
        t.value.literal = true;
    }

    void lex_radix(Token& t) {
        const u32 start = col();
        ++pos_;  // '&'
        int base = 8;
        if (s_[pos_] == u'h' || s_[pos_] == u'H') { base = 16; ++pos_; }
        else if (s_[pos_] == u'o' || s_[pos_] == u'O') { base = 8; ++pos_; }
        u64 v = 0;
        int digits = 0;
        for (;;) {
            if (pos_ >= s_.size()) break;
            const char16_t c = s_[pos_];
            int d = -1;
            if (is_digit(c)) d = c - u'0';
            else if (base == 16 && c >= u'a' && c <= u'f') d = c - u'a' + 10;
            else if (base == 16 && c >= u'A' && c <= u'F') d = c - u'A' + 10;
            if (d < 0 || d >= base) break;
            v = v * static_cast<u64>(base) + static_cast<u64>(d);
            ++digits;
            ++pos_;
        }
        if (digits == 0 || v > 0xFFFFFFFFull) fail(cerr::Syntax, start);
        if (pos_ < s_.size() && s_[pos_] == u'&') ++pos_;  // the Long type suffix
        i32 value;
        if (base == 16 && digits <= 4) value = static_cast<i16>(static_cast<u16>(v));
        else if (base == 8 && v <= 0xFFFF && digits <= 6) value = static_cast<i16>(static_cast<u16>(v));
        else value = static_cast<i32>(static_cast<u32>(v));
        t.kind = Tk::Number;
        if (value > -32768 && value <= 32767) t.value = Value::i2(static_cast<i16>(value));
        else t.value = Value::i4(value);
        t.value.literal = true;
    }

    void lex_ident(Token& t) {
        t.kind = Tk::Ident;
        if (s_[pos_] == u'[') {
            ++pos_;
            while (pos_ < s_.size() && s_[pos_] != u']' && s_[pos_] != u'\r' && s_[pos_] != u'\n')
                t.text.push_back(s_[pos_++]);
            if (pos_ >= s_.size() || s_[pos_] != u']') fail(cerr::ExpectedRBracket, col());
            ++pos_;
            t.bracketed = true;
            return;
        }
        while (pos_ < s_.size() && is_ident_char(s_[pos_])) t.text.push_back(s_[pos_++]);
        if (t.text.size() > kMaxIdentifier) fail(cerr::IdentifierTooLong, t.column);
        auto it = keywords().find(fold(t.text));
        if (it != keywords().end()) t.kw = it->second;
    }

    void lex_punct(Token& t) {
        const char16_t c = s_[pos_];
        t.kind = Tk::Punct;
        auto two = [&](char16_t n) { return pos_ + 1 < s_.size() && s_[pos_ + 1] == n; };
        switch (c) {
        case u'<':
            if (two(u'>')) { t.text = u"<>"; pos_ += 2; return; }
            if (two(u'=')) { t.text = u"<="; pos_ += 2; return; }
            t.text = u"<"; ++pos_; return;
        case u'>':
            if (two(u'=')) { t.text = u">="; pos_ += 2; return; }
            t.text = u">"; ++pos_; return;
        case u'=':
            if (two(u'<')) { t.text = u"<="; pos_ += 2; return; }
            if (two(u'>')) { t.text = u">="; pos_ += 2; return; }
            t.text = u"="; ++pos_; return;
        case u'+': case u'-': case u'*': case u'/': case u'\\': case u'^': case u'&': case u'(': case u')':
        case u',': case u'.':
            t.text = std::u16string(1, c);
            ++pos_;
            return;
        default:
            fail(cerr::InvalidCharacter, col());
        }
    }

    std::u16string_view s_;
    usize pos_{0};
    usize line_start_{0};
    u32 line_;
};

// ---- parser ---------------------------------------------------------------------

enum class Ctx : u8 { Global, Sub, Function, Property, Class };

class Parser {
public:
    Parser(std::vector<Token> toks, std::shared_ptr<Program> prog) : t_(std::move(toks)), prog_(std::move(prog)) {}

    void program() {
        bool first = true;
        for (;;) {
            skip_eos();
            if (peek().kind == Tk::Eof) break;
            if (is_kw(Kw::Option)) {
                const Token& o = next();
                if (!is_kw(Kw::Explicit)) fail(cerr::Syntax, peek());
                next();
                if (!first) fail(cerr::MustBeFirst, o);
                prog_->option_explicit = true;
                end_of_statement();
                first = false;
                continue;
            }
            first = false;
            global_item(prog_->body);
        }
    }

    ExprPtr expression_only() {
        skip_eos();
        ExprPtr e = expr();
        skip_eos();
        if (peek().kind != Tk::Eof) fail(cerr::ExpectedEndOfStatement, peek());
        return e;
    }

private:
    // -- tokens --
    const Token& peek(usize k = 0) const { return t_[std::min(i_ + k, t_.size() - 1)]; }
    const Token& next() { return t_[std::min(i_++, t_.size() - 1)]; }
    [[nodiscard]] bool is_kw(Kw k, usize ahead = 0) const {
        const Token& t = peek(ahead);
        return t.kind == Tk::Ident && !t.bracketed && t.kw == k;
    }
    [[nodiscard]] bool is_punct(std::u16string_view p, usize ahead = 0) const {
        const Token& t = peek(ahead);
        return t.kind == Tk::Punct && t.text == p;
    }
    [[nodiscard]] bool at_eos() const { return peek().kind == Tk::Eos || peek().kind == Tk::Eof; }
    [[noreturn]] void fail(i32 number, const Token& at) const { throw compile_error(number, at.line, at.column); }
    void skip_eos() {
        while (peek().kind == Tk::Eos) next();
    }
    void expect_kw(Kw k, i32 err) {
        if (!is_kw(k)) fail(err, peek());
        next();
    }
    void expect_punct(std::u16string_view p, i32 err) {
        if (!is_punct(p)) fail(err, peek());
        next();
    }
    void end_of_statement() {
        if (!at_eos()) fail(cerr::ExpectedEndOfStatement, peek());
    }
    /// An identifier usable as a name (not a reserved word).
    std::u16string name(i32 err = cerr::ExpectedIdentifier) {
        const Token& t = peek();
        if (t.kind != Tk::Ident || (!t.bracketed && reserved(t.kw))) fail(err, t);
        next();
        return t.text;
    }
    /// Any identifier or keyword (after '.').
    std::u16string member_name() {
        const Token& t = peek();
        if (t.kind != Tk::Ident) fail(cerr::ExpectedIdentifier, t);
        next();
        return t.text;
    }

    // -- declarations --
    void global_item(Block& out) {
        bool is_private = false, is_public = false, is_default = false;
        if (is_kw(Kw::Private) || is_kw(Kw::Public)) {
            is_private = is_kw(Kw::Private);
            is_public = !is_private;
            const Token& mod = next();
            if (is_kw(Kw::Default)) {
                next();
                is_default = true;
            }
            if (is_kw(Kw::Sub) || is_kw(Kw::Function) || is_kw(Kw::Property)) {
                if (is_default) fail(cerr::InsideClass, mod);
                auto p = procedure(Ctx::Global, !is_private, false);
                add_proc(prog_->procs, p);
                return;
            }
            if (is_default) fail(cerr::Syntax, peek());
            if (is_kw(Kw::Const)) {
                next();
                out.push_back(const_stmt(mod));
                return;
            }
            // Public x, Private y(3)
            auto s = std::make_unique<Stmt>();
            s->kind = StmtKind::Dim;
            s->line = mod.line;
            s->column = mod.column;
            s->is_private = is_private;
            dim_list(*s, false);
            end_of_statement();
            declare_globals(*s);
            out.push_back(std::move(s));
            return;
        }
        if (is_kw(Kw::Sub) || is_kw(Kw::Function) || is_kw(Kw::Property)) {
            auto p = procedure(Ctx::Global, true, false);
            add_proc(prog_->procs, p);
            return;
        }
        if (is_kw(Kw::Class)) {
            class_def();
            return;
        }
        (void)is_public;
        statement_line(out, Ctx::Global);
    }

    void add_proc(std::vector<std::shared_ptr<Proc>>& list, const std::shared_ptr<Proc>& p) {
        // A later procedure of the same name replaces an earlier one
        // (measured: err_compile_name_redefined runs).
        for (auto& q : list) {
            if (iequals(q->name, p->name) && q->kind == p->kind) {
                q = p;
                return;
            }
        }
        list.push_back(p);
    }

    void declare_globals(const Stmt& s) {
        for (const DimItem& d : s.dims) {
            const std::u16string key = fold(d.name);
            if (!globals_.insert(key).second) throw compile_error(cerr::NameRedefined, d.line, d.column);
        }
    }

    StmtPtr const_stmt(const Token& at) {
        auto s = std::make_unique<Stmt>();
        s->kind = StmtKind::Const;
        s->line = at.line;
        s->column = at.column;
        for (;;) {
            const Token nt = peek();
            std::u16string n = name();
            expect_punct(u"=", cerr::ExpectedEquals);
            ExprPtr v = expr();
            if (!constant_expr(*v)) fail(cerr::ExpectedLiteral, peek());
            if (cur_ctx_ == Ctx::Global && !in_proc_) {
                if (!globals_.insert(fold(n)).second) fail(cerr::NameRedefined, nt);
            }
            s->consts.emplace_back(std::move(n), std::move(v));
            if (!is_punct(u",")) break;
            next();
        }
        end_of_statement();
        return s;
    }

    [[nodiscard]] static bool constant_expr(const Expr& e) {
        if (e.kind == ExprKind::Literal) return true;
        if (e.kind == ExprKind::Unary && (e.op == Op::Neg || e.op == Op::Plus) && e.a) return constant_expr(*e.a);
        if (e.kind == ExprKind::Paren && e.a) return constant_expr(*e.a);
        return false;
    }

    void dim_list(Stmt& s, bool redim) {
        for (;;) {
            DimItem d;
            const Token& nt = peek();
            d.line = nt.line;
            d.column = nt.column;
            d.name = name();
            if (is_punct(u"(")) {
                next();
                d.is_array = true;
                if (!is_punct(u")")) {
                    for (;;) {
                        if (redim) {
                            d.bounds.push_back(expr());
                        } else {
                            const Token& bt = peek();
                            if (bt.kind != Tk::Number) fail(cerr::ExpectedInteger, bt);
                            auto e = std::make_unique<Expr>();
                            e->kind = ExprKind::Literal;
                            e->value = bt.value;
                            e->line = bt.line;
                            e->column = bt.column;
                            next();
                            d.bounds.push_back(std::move(e));
                        }
                        if (!is_punct(u",")) break;
                        next();
                    }
                }
                expect_punct(u")", cerr::ExpectedRParen);
            } else if (redim) {
                fail(cerr::ExpectedLParen, peek());
            }
            s.dims.push_back(std::move(d));
            if (!is_punct(u",")) break;
            next();
        }
    }

    std::shared_ptr<Proc> procedure(Ctx outer, bool is_public, bool is_default) {
        auto p = std::make_shared<Proc>();
        p->is_public = is_public;
        p->is_default = is_default;
        p->context = prog_->context;
        const Token& kw = next();
        p->line = kw.line;
        p->column = kw.column;
        Ctx ctx;
        Kw end_kw;
        if (kw.kw == Kw::Sub) {
            p->kind = ProcKind::Sub;
            ctx = Ctx::Sub;
            end_kw = Kw::Sub;
        } else if (kw.kw == Kw::Function) {
            p->kind = ProcKind::Function;
            ctx = Ctx::Function;
            end_kw = Kw::Function;
        } else {
            if (outer != Ctx::Class) fail(cerr::InsideClass, kw);
            if (is_kw(Kw::Get)) p->kind = ProcKind::PropertyGet;
            else if (is_kw(Kw::Let)) p->kind = ProcKind::PropertyLet;
            else if (is_kw(Kw::Set)) p->kind = ProcKind::PropertySet;
            else fail(cerr::ExpectedLetSetGet, peek());
            next();
            ctx = Ctx::Property;
            end_kw = Kw::Property;
        }
        p->name = name();
        if (is_punct(u"(")) {
            next();
            if (!is_punct(u")")) {
                for (;;) {
                    Param prm;
                    if (is_kw(Kw::ByVal)) { next(); prm.by_val = true; }
                    else if (is_kw(Kw::ByRef)) { next(); }
                    prm.name = name();
                    if (is_punct(u"(")) {
                        next();
                        expect_punct(u")", cerr::ExpectedRParen);
                        prm.is_array = true;
                    }
                    for (const Param& q : p->params)
                        if (iequals(q.name, prm.name)) fail(cerr::NameRedefined, peek());
                    p->params.push_back(std::move(prm));
                    if (!is_punct(u",")) break;
                    next();
                }
            }
            expect_punct(u")", cerr::ExpectedRParen);
        }
        if ((p->kind == ProcKind::PropertyLet || p->kind == ProcKind::PropertySet) && p->params.empty())
            fail(cerr::PropertyNeedsArg, peek());
        end_of_statement();
        const Ctx saved = cur_ctx_;
        const bool saved_in = in_proc_;
        auto saved_locals = std::move(locals_);
        locals_.clear();
        for (const Param& prm : p->params) locals_.insert(fold(prm.name));
        cur_ctx_ = ctx;
        in_proc_ = true;
        for (;;) {
            skip_eos();
            if (peek().kind == Tk::Eof) fail(cerr::ExpectedEnd, peek());
            if (is_kw(Kw::End) && is_kw(end_kw, 1)) {
                next();
                next();
                break;
            }
            if (is_kw(Kw::End) && (is_kw(Kw::Sub, 1) || is_kw(Kw::Function, 1) || is_kw(Kw::Property, 1))) {
                fail(end_kw == Kw::Sub ? cerr::ExpectedSub : end_kw == Kw::Function ? cerr::ExpectedFunction
                                                                                     : cerr::ExpectedProperty,
                     peek(1));
            }
            if (is_kw(Kw::Sub) || is_kw(Kw::Function) || is_kw(Kw::Class) || is_kw(Kw::Property))
                fail(cerr::ExpectedEnd, peek());
            statement_line(p->body, ctx);
        }
        cur_ctx_ = saved;
        in_proc_ = saved_in;
        locals_ = std::move(saved_locals);
        end_of_statement();
        return p;
    }

    void class_def() {
        const Token& kw = next();
        (void)kw;
        auto c = std::make_shared<ClassDef>();
        c->name = name();
        end_of_statement();
        std::unordered_set<std::u16string> names;
        for (;;) {
            skip_eos();
            if (peek().kind == Tk::Eof) fail(cerr::ExpectedEnd, peek());
            if (is_kw(Kw::End)) {
                next();
                expect_kw(Kw::Class, cerr::ExpectedClass);
                end_of_statement();
                break;
            }
            bool is_public = true, is_default = false, has_mod = false;
            Token mod = peek();
            if (is_kw(Kw::Private) || is_kw(Kw::Public)) {
                is_public = is_kw(Kw::Public);
                has_mod = true;
                next();
                if (is_kw(Kw::Default)) {
                    is_default = true;
                    next();
                }
            } else if (is_kw(Kw::Default)) {
                fail(cerr::DefaultNeedsPublic, peek());
            }
            if (is_default && !is_public) fail(cerr::DefaultNeedsPublic, mod);
            if (is_kw(Kw::Sub) || is_kw(Kw::Function) || is_kw(Kw::Property)) {
                if (is_default && is_kw(Kw::Sub)) {
                    // "Public Default Sub" is accepted (a default method).
                }
                auto p = procedure(Ctx::Class, is_public, is_default);
                if (is_default && p->kind != ProcKind::PropertyGet && p->kind != ProcKind::Function &&
                    p->kind != ProcKind::Sub)
                    fail(cerr::DefaultOnlyGet, mod);
                if ((iequals(p->name, u"Class_Initialize") || iequals(p->name, u"Class_Terminate")) &&
                    !p->params.empty())
                    fail(cerr::InitTerminateArgs, mod);
                if (is_default) {
                    if (c->default_member) fail(cerr::MultipleDefault, mod);
                    c->default_member = p;
                }
                add_proc(c->procs, p);
                continue;
            }
            if (is_default) fail(cerr::DefaultOnlyOn, peek());
            if (is_kw(Kw::Dim)) {
                next();
            } else if (!has_mod) {
                fail(cerr::Syntax, peek());
            }
            Stmt tmp;
            dim_list(tmp, false);
            end_of_statement();
            for (DimItem& d : tmp.dims) {
                if (!names.insert(fold(d.name)).second) throw compile_error(cerr::NameRedefined, d.line, d.column);
                c->vars.push_back(ClassVar{std::move(d), is_public});
            }
        }
        for (auto& existing : prog_->classes) {
            if (iequals(existing->name, c->name)) {
                existing = c;
                return;
            }
        }
        prog_->classes.push_back(c);
    }

    // -- statements --
    /// One statement (and, for a single-line If, the rest of its line).
    void statement_line(Block& out, Ctx ctx) {
        out.push_back(statement(ctx));
        if (peek().kind == Tk::Eos) {
            next();
            return;
        }
        if (peek().kind == Tk::Eof) return;
        fail(cerr::ExpectedEndOfStatement, peek());
    }

    StmtPtr statement(Ctx ctx) {
        const Token& t = peek();
        auto s = std::make_unique<Stmt>();
        s->line = t.line;
        s->column = t.column;
        if (t.kind == Tk::Ident && !t.bracketed) {
            switch (t.kw) {
            case Kw::Dim: {
                next();
                s->kind = StmtKind::Dim;
                dim_list(*s, false);
                if (!in_proc_) declare_globals(*s);
                else declare_locals(*s);
                return s;
            }
            case Kw::ReDim: {
                next();
                s->kind = StmtKind::ReDim;
                if (is_kw(Kw::Preserve)) {
                    next();
                    s->preserve = true;
                }
                dim_list(*s, true);
                return s;
            }
            case Kw::Const: {
                next();
                auto c = const_stmt(t);
                c->line = t.line;
                c->column = t.column;
                // const_stmt consumed the end of statement check already.
                return c;
            }
            case Kw::If: return if_stmt(ctx);
            case Kw::Select: return select_stmt(ctx);
            case Kw::For: return for_stmt(ctx);
            case Kw::Do: return do_stmt(ctx);
            case Kw::While: return while_stmt(ctx);
            case Kw::With: return with_stmt(ctx);
            case Kw::Exit: {
                next();
                s->kind = StmtKind::Exit;
                const Token& w = peek();
                if (is_kw(Kw::Do)) {
                    if (do_depth_ == 0) fail(cerr::InvalidExit, w);
                    s->exit = ExitKind::Do;
                } else if (is_kw(Kw::For)) {
                    if (for_depth_ == 0) fail(cerr::InvalidExit, w);
                    s->exit = ExitKind::For;
                } else if (is_kw(Kw::Function)) {
                    if (ctx != Ctx::Function) fail(cerr::InvalidExit, w);
                    s->exit = ExitKind::Function;
                } else if (is_kw(Kw::Sub)) {
                    if (ctx != Ctx::Sub) fail(cerr::InvalidExit, w);
                    s->exit = ExitKind::Sub;
                } else if (is_kw(Kw::Property)) {
                    if (ctx != Ctx::Property) fail(cerr::InvalidExit, w);
                    s->exit = ExitKind::Property;
                } else {
                    fail(cerr::Syntax, w);
                }
                next();
                return s;
            }
            case Kw::On: {
                next();
                expect_kw(Kw::Error, cerr::Syntax);
                if (is_kw(Kw::Resume)) {
                    next();
                    expect_kw(Kw::Next, cerr::Syntax);
                    s->kind = StmtKind::OnErrorResume;
                } else if (is_kw(Kw::GoTo)) {
                    next();
                    const Token& z = peek();
                    if (z.kind != Tk::Number || z.value.i != 0) fail(cerr::Syntax, z);
                    next();
                    s->kind = StmtKind::OnErrorGoto0;
                } else {
                    fail(cerr::Syntax, peek());
                }
                return s;
            }
            case Kw::Erase: {
                next();
                s->kind = StmtKind::Erase;
                for (;;) {
                    DimItem d;
                    d.line = peek().line;
                    d.column = peek().column;
                    d.name = name();
                    s->dims.push_back(std::move(d));
                    if (!is_punct(u",")) break;
                    next();
                }
                return s;
            }
            case Kw::Stop: next(); s->kind = StmtKind::Nop; return s;
            case Kw::Set: {
                next();
                s->kind = StmtKind::Set;
                s->target = target_expr();
                expect_punct(u"=", cerr::ExpectedEquals);
                s->value = expr();
                return s;
            }
            case Kw::Call: {
                next();
                s->kind = StmtKind::CallStmt;
                s->call_keyword = true;
                s->target = target_expr();
                return s;
            }
            case Kw::Loop:
                fail(cerr::LoopWithoutDo, t);
            case Kw::Next:
                fail(cerr::UnexpectedNext, t);
            case Kw::Wend:
            case Kw::Else:
            case Kw::ElseIf:
            case Kw::End:
            case Kw::Case:
                fail(cerr::ExpectedStatement, t);
            case Kw::Sub: case Kw::Function: case Kw::Class:
                fail(cerr::Syntax, t);
            case Kw::Private: case Kw::Public:
                if (in_proc_) fail(cerr::Syntax, t);
                break;
            case Kw::Me:
            case Kw::None: case Kw::Default: case Kw::Error: case Kw::Explicit: case Kw::Get: case Kw::Let:
            case Kw::Property: case Kw::Step: case Kw::Resume:
                break;
            default:
                if (t.kw != Kw::None && reserved(t.kw)) fail(cerr::ExpectedStatement, t);
                break;
            }
        }
        if (t.kind == Tk::Punct && t.text == u".") {
            // .member inside With
        } else if (t.kind != Tk::Ident) {
            fail(cerr::ExpectedStatement, t);
        }
        return call_or_assign(std::move(s));
    }

    void declare_locals(const Stmt& s) {
        for (const DimItem& d : s.dims) {
            if (!locals_.insert(fold(d.name)).second) throw compile_error(cerr::NameRedefined, d.line, d.column);
        }
    }

    StmtPtr call_or_assign(StmtPtr s) {
        const usize start = i_;
        ExprPtr target = target_expr();
        if (is_punct(u"=")) {
            next();
            s->kind = StmtKind::Assign;
            s->target = std::move(target);
            s->value = expr();
            return s;
        }
        s->kind = StmtKind::CallStmt;
        if (at_eos() || is_kw(Kw::Else)) {
            // name(a) is name with one parenthesised (ByVal) argument;
            // name(a, b) is a compilation error.
            if (target->kind == ExprKind::Call && last_call_parens_) {
                if (target->args.size() > 1) fail(cerr::ParenSub, peek());
                ExprPtr callee = std::move(target->a);
                if (target->args.size() == 1 && target->args[0]) {
                    auto p = std::make_unique<Expr>();
                    p->kind = ExprKind::Paren;
                    p->line = target->args[0]->line;
                    p->column = target->args[0]->column;
                    p->a = std::move(target->args[0]);
                    s->args.push_back(std::move(p));
                } else if (target->args.size() == 1) {
                    fail(cerr::Syntax, peek());
                }
                s->target = std::move(callee);
                return s;
            }
            s->target = std::move(target);
            return s;
        }
        // Arguments without parentheses. When the target's last part was a
        // parenthesised group, that group was really the start of the first
        // argument expression: re-read from its '('.
        if (target->kind == ExprKind::Call && last_call_parens_) {
            i_ = last_paren_pos_;
            (void)start;
            ExprPtr callee = std::move(target->a);
            s->target = std::move(callee);
        } else {
            s->target = std::move(target);
        }
        arg_list(s->args);
        return s;
    }

    void arg_list(std::vector<ExprPtr>& args) {
        for (;;) {
            if (is_punct(u",")) {
                args.push_back(nullptr);
                next();
                continue;
            }
            if (at_eos() || is_kw(Kw::Else)) {
                if (!args.empty() && args.back() == nullptr) {
                    // trailing comma: one more omitted argument
                }
                break;
            }
            args.push_back(expr());
            if (!is_punct(u",")) break;
            next();
            if (at_eos() || is_kw(Kw::Else)) args.push_back(nullptr);
        }
    }

    /// The left side of an assignment or a call statement: a name or .name
    /// followed by member accesses and parenthesised argument lists.
    ExprPtr target_expr() {
        const Token& t = peek();
        ExprPtr e;
        if (t.kind == Tk::Punct && t.text == u".") {
            next();
            e = std::make_unique<Expr>();
            e->kind = ExprKind::WithMember;
            e->line = t.line;
            e->column = t.column;
            e->name = member_name();
        } else if (is_kw(Kw::Me)) {
            next();
            if (cur_ctx_ == Ctx::Global && !in_class_) {
                // Me at script level is the global object.
            }
            e = std::make_unique<Expr>();
            e->kind = ExprKind::Me;
            e->line = t.line;
            e->column = t.column;
        } else {
            e = std::make_unique<Expr>();
            e->kind = ExprKind::Name;
            e->line = t.line;
            e->column = t.column;
            e->name = name(cerr::ExpectedStatement);
        }
        return postfix(std::move(e));
    }

    ExprPtr postfix(ExprPtr e) {
        last_call_parens_ = false;
        for (;;) {
            // "a .b" is a call of a with ".b" (a With member) as argument.
            if (is_punct(u".") && !peek().space_before) {
                const Token& dot = next();
                auto m = std::make_unique<Expr>();
                m->kind = ExprKind::Member;
                m->line = dot.line;
                m->column = dot.column;
                m->name = member_name();
                m->a = std::move(e);
                e = std::move(m);
                last_call_parens_ = false;
                continue;
            }
            if (is_punct(u"(")) {
                const usize at = i_;
                const Token& lp = next();
                auto c = std::make_unique<Expr>();
                c->kind = ExprKind::Call;
                c->line = lp.line;
                c->column = lp.column;
                c->a = std::move(e);
                if (!is_punct(u")")) {
                    for (;;) {
                        if (is_punct(u",")) {
                            c->args.push_back(nullptr);
                            next();
                            if (is_punct(u")")) c->args.push_back(nullptr);
                            continue;
                        }
                        if (is_punct(u")")) break;
                        c->args.push_back(expr());
                        if (is_punct(u",")) {
                            next();
                            if (is_punct(u")")) c->args.push_back(nullptr);
                            continue;
                        }
                        break;
                    }
                }
                expect_punct(u")", cerr::ExpectedRParen);
                e = std::move(c);
                last_call_parens_ = true;
                last_paren_pos_ = at;
                continue;
            }
            return e;
        }
    }

    StmtPtr if_stmt(Ctx ctx) {
        const Token& t = next();
        auto s = std::make_unique<Stmt>();
        s->kind = StmtKind::If;
        s->line = t.line;
        s->column = t.column;
        s->conds.push_back(expr());
        expect_kw(Kw::Then, cerr::ExpectedThen);
        if (!at_eos()) {
            // Single-line If: statements up to Else / end of line.
            Block then_block;
            single_line_block(then_block, ctx);
            s->blocks.push_back(std::move(then_block));
            if (is_kw(Kw::Else)) {
                next();
                Block else_block;
                single_line_block(else_block, ctx);
                s->blocks.push_back(std::move(else_block));
                s->has_else = true;
            }
            if (is_kw(Kw::End) && is_kw(Kw::If, 1)) {
                next();
                next();
            }
            return s;
        }
        s->blocks.emplace_back();
        for (;;) {
            skip_eos();
            if (peek().kind == Tk::Eof) fail(cerr::ExpectedEnd, peek());
            if (is_kw(Kw::ElseIf)) {
                next();
                s->conds.push_back(expr());
                expect_kw(Kw::Then, cerr::ExpectedThen);
                s->blocks.emplace_back();
                if (!at_eos()) {
                    statement_line(s->blocks.back(), ctx);
                }
                continue;
            }
            if (is_kw(Kw::Else)) {
                next();
                s->has_else = true;
                s->blocks.emplace_back();
                if (!at_eos()) statement_line(s->blocks.back(), ctx);
                for (;;) {
                    skip_eos();
                    if (peek().kind == Tk::Eof) fail(cerr::ExpectedEnd, peek());
                    if (is_kw(Kw::End) && is_kw(Kw::If, 1)) break;
                    if (is_kw(Kw::End)) fail(cerr::ExpectedIf, peek(1));
                    if (is_kw(Kw::Else) || is_kw(Kw::ElseIf)) fail(cerr::ExpectedEnd, peek());
                    statement_line(s->blocks.back(), ctx);
                }
            }
            if (is_kw(Kw::End) && is_kw(Kw::If, 1)) {
                next();
                next();
                return s;
            }
            if (is_kw(Kw::End) && !is_kw(Kw::If, 1) && !is_kw(Kw::Sub, 1) && !is_kw(Kw::Function, 1) &&
                !is_kw(Kw::Property, 1) && !is_kw(Kw::Select, 1) && !is_kw(Kw::With, 1) && !is_kw(Kw::Class, 1))
                fail(cerr::ExpectedIf, peek(1));
            if (is_kw(Kw::End)) fail(cerr::ExpectedIf, peek(1));
            statement_line(s->blocks.back(), ctx);
        }
    }

    void single_line_block(Block& out, Ctx ctx) {
        for (;;) {
            out.push_back(statement(ctx));
            if (peek().kind == Tk::Eos && peek().eos == u':') {
                next();
                if (is_kw(Kw::Else) || at_eos()) break;
                continue;
            }
            break;
        }
    }

    StmtPtr select_stmt(Ctx ctx) {
        const Token& t = next();
        auto s = std::make_unique<Stmt>();
        s->kind = StmtKind::Select;
        s->line = t.line;
        s->column = t.column;
        expect_kw(Kw::Case, cerr::ExpectedCase);
        s->value = expr();
        end_of_statement();
        bool saw_else = false;
        for (;;) {
            skip_eos();
            if (peek().kind == Tk::Eof) fail(cerr::ExpectedEnd, peek());
            if (is_kw(Kw::End)) {
                next();
                expect_kw(Kw::Select, cerr::ExpectedSelect);
                return s;
            }
            if (is_kw(Kw::Case)) {
                if (saw_else) fail(cerr::ExpectedEnd, peek());
                next();
                CaseClause c;
                if (is_kw(Kw::Else)) {
                    next();
                    saw_else = true;
                } else {
                    for (;;) {
                        c.values.push_back(expr());
                        if (!is_punct(u",")) break;
                        next();
                    }
                }
                if (peek().kind == Tk::Eos) next();
                else if (peek().kind != Tk::Eof) fail(cerr::ExpectedEndOfStatement, peek());
                s->cases.push_back(std::move(c));
                continue;
            }
            if (s->cases.empty()) {
                // A statement before the first Case: the error is reported at
                // the start of the next line (measured: err_compile_case).
                while (peek().kind != Tk::Eos && peek().kind != Tk::Eof) next();
                skip_eos();
                fail(cerr::Syntax, peek());
            }
            statement_line(s->cases.back().body, ctx);
        }
    }

    StmtPtr for_stmt(Ctx ctx) {
        const Token& t = next();
        auto s = std::make_unique<Stmt>();
        s->line = t.line;
        s->column = t.column;
        if (is_kw(Kw::Each)) {
            next();
            s->kind = StmtKind::ForEach;
            auto v = std::make_unique<Expr>();
            v->kind = ExprKind::Name;
            v->line = peek().line;
            v->column = peek().column;
            v->name = name(cerr::InvalidForVariable);
            s->target = std::move(v);
            expect_kw(Kw::In, cerr::ExpectedIn);
            s->value = expr();
        } else {
            s->kind = StmtKind::For;
            auto v = std::make_unique<Expr>();
            v->kind = ExprKind::Name;
            v->line = peek().line;
            v->column = peek().column;
            v->name = name(cerr::InvalidForVariable);
            s->target = std::move(v);
            expect_punct(u"=", cerr::ExpectedEquals);
            s->value = expr();
            expect_kw(Kw::To, cerr::ExpectedTo);
            s->to = expr();
            if (is_kw(Kw::Step)) {
                next();
                s->step = expr();
            }
        }
        end_of_statement();
        s->blocks.emplace_back();
        ++for_depth_;
        for (;;) {
            skip_eos();
            if (peek().kind == Tk::Eof) fail(cerr::ExpectedNext, peek());
            if (is_kw(Kw::Next)) {
                next();
                break;
            }
            if (is_kw(Kw::Loop)) fail(cerr::LoopWithoutDo, peek());
            if (is_kw(Kw::End) || is_kw(Kw::Wend)) fail(cerr::ExpectedNext, peek());
            statement_line(s->blocks.back(), ctx);
        }
        --for_depth_;
        return s;
    }

    StmtPtr do_stmt(Ctx ctx) {
        const Token& t = next();
        auto s = std::make_unique<Stmt>();
        s->kind = StmtKind::Do;
        s->line = t.line;
        s->column = t.column;
        if (is_kw(Kw::While) || is_kw(Kw::Until)) {
            s->until = is_kw(Kw::Until);
            next();
            s->value = expr();
        }
        if (!at_eos()) fail(cerr::ExpectedWhileUntilEos, peek());
        s->blocks.emplace_back();
        ++do_depth_;
        for (;;) {
            skip_eos();
            if (peek().kind == Tk::Eof) fail(cerr::ExpectedLoop, peek());
            if (is_kw(Kw::Loop)) {
                next();
                break;
            }
            if (is_kw(Kw::Next)) fail(cerr::UnexpectedNext, peek());
            if (is_kw(Kw::End) || is_kw(Kw::Wend)) fail(cerr::ExpectedLoop, peek());
            statement_line(s->blocks.back(), ctx);
        }
        --do_depth_;
        if (is_kw(Kw::While) || is_kw(Kw::Until)) {
            if (s->value) fail(cerr::ExpectedEndOfStatement, peek());
            s->until = is_kw(Kw::Until);
            s->test_after = true;
            next();
            s->value = expr();
        } else if (!at_eos()) {
            fail(cerr::ExpectedWhileUntilEos, peek());
        }
        return s;
    }

    StmtPtr while_stmt(Ctx ctx) {
        const Token& t = next();
        auto s = std::make_unique<Stmt>();
        s->kind = StmtKind::While;
        s->line = t.line;
        s->column = t.column;
        s->value = expr();
        end_of_statement();
        s->blocks.emplace_back();
        for (;;) {
            skip_eos();
            if (peek().kind == Tk::Eof) fail(cerr::ExpectedWend, peek());
            if (is_kw(Kw::Wend)) {
                next();
                break;
            }
            if (is_kw(Kw::End) || is_kw(Kw::Loop) || is_kw(Kw::Next)) fail(cerr::ExpectedWend, peek());
            statement_line(s->blocks.back(), ctx);
        }
        return s;
    }

    StmtPtr with_stmt(Ctx ctx) {
        const Token& t = next();
        auto s = std::make_unique<Stmt>();
        s->kind = StmtKind::With;
        s->line = t.line;
        s->column = t.column;
        s->target = expr();
        end_of_statement();
        s->blocks.emplace_back();
        ++with_depth_;
        for (;;) {
            skip_eos();
            if (peek().kind == Tk::Eof) fail(cerr::ExpectedEnd, peek());
            if (is_kw(Kw::End) && is_kw(Kw::With, 1)) {
                next();
                next();
                break;
            }
            if (is_kw(Kw::End) && !is_kw(Kw::If, 1) && !is_kw(Kw::Select, 1))
                fail(cerr::ExpectedWith, peek(1));
            statement_line(s->blocks.back(), ctx);
        }
        --with_depth_;
        return s;
    }

    // -- expressions --
    ExprPtr binary(Op op, ExprPtr a, ExprPtr b, const Token& at) {
        auto e = std::make_unique<Expr>();
        e->kind = ExprKind::Binary;
        e->op = op;
        e->line = at.line;
        e->column = at.column;
        e->a = std::move(a);
        e->b = std::move(b);
        return e;
    }

    ExprPtr expr() { return imp(); }

    ExprPtr imp() {
        ExprPtr e = eqv();
        while (is_kw(Kw::Imp)) {
            const Token& t = next();
            e = binary(Op::Imp, std::move(e), eqv(), t);
        }
        return e;
    }
    ExprPtr eqv() {
        ExprPtr e = xor_();
        while (is_kw(Kw::Eqv)) {
            const Token& t = next();
            e = binary(Op::Eqv, std::move(e), xor_(), t);
        }
        return e;
    }
    ExprPtr xor_() {
        ExprPtr e = or_();
        while (is_kw(Kw::Xor)) {
            const Token& t = next();
            e = binary(Op::Xor, std::move(e), or_(), t);
        }
        return e;
    }
    ExprPtr or_() {
        ExprPtr e = and_();
        while (is_kw(Kw::Or)) {
            const Token& t = next();
            e = binary(Op::Or, std::move(e), and_(), t);
        }
        return e;
    }
    ExprPtr and_() {
        ExprPtr e = not_();
        while (is_kw(Kw::And)) {
            const Token& t = next();
            e = binary(Op::And, std::move(e), not_(), t);
        }
        return e;
    }
    ExprPtr not_() {
        if (is_kw(Kw::Not)) {
            const Token& t = next();
            auto e = std::make_unique<Expr>();
            e->kind = ExprKind::Unary;
            e->op = Op::Not;
            e->line = t.line;
            e->column = t.column;
            e->a = not_();
            return e;
        }
        return compare();
    }
    ExprPtr compare() {
        ExprPtr e = concat();
        for (;;) {
            Op op;
            if (is_punct(u"=")) op = Op::Eq;
            else if (is_punct(u"<>")) op = Op::Ne;
            else if (is_punct(u"<")) op = Op::Lt;
            else if (is_punct(u">")) op = Op::Gt;
            else if (is_punct(u"<=")) op = Op::Le;
            else if (is_punct(u">=")) op = Op::Ge;
            else if (is_kw(Kw::Is)) op = Op::Is;
            else return e;
            const Token& t = next();
            e = binary(op, std::move(e), concat(), t);
        }
    }
    ExprPtr concat() {
        ExprPtr e = additive();
        while (is_punct(u"&")) {
            const Token& t = next();
            e = binary(Op::Concat, std::move(e), additive(), t);
        }
        return e;
    }
    ExprPtr additive() {
        ExprPtr e = modulo();
        for (;;) {
            Op op;
            if (is_punct(u"+")) op = Op::Add;
            else if (is_punct(u"-")) op = Op::Sub;
            else return e;
            const Token& t = next();
            e = binary(op, std::move(e), modulo(), t);
        }
    }
    ExprPtr modulo() {
        ExprPtr e = intdiv();
        while (is_kw(Kw::Mod)) {
            const Token& t = next();
            e = binary(Op::Mod, std::move(e), intdiv(), t);
        }
        return e;
    }
    ExprPtr intdiv() {
        ExprPtr e = multiplicative();
        while (is_punct(u"\\")) {
            const Token& t = next();
            e = binary(Op::IntDiv, std::move(e), multiplicative(), t);
        }
        return e;
    }
    ExprPtr multiplicative() {
        ExprPtr e = unary();
        for (;;) {
            Op op;
            if (is_punct(u"*")) op = Op::Mul;
            else if (is_punct(u"/")) op = Op::Div;
            else return e;
            const Token& t = next();
            e = binary(op, std::move(e), unary(), t);
        }
    }
    /// A primary with any number of leading unary signs.
    ExprPtr unary_operand() {
        if (is_punct(u"-") || is_punct(u"+")) {
            const Token& u = next();
            auto n = std::make_unique<Expr>();
            n->kind = ExprKind::Unary;
            n->op = u.text == u"-" ? Op::Neg : Op::Plus;
            n->line = u.line;
            n->column = u.column;
            n->a = unary_operand();
            return n;
        }
        return primary();
    }
    /// Negation binds tighter than ^: -x^2 is (-x)^2, 2^-x is 2^(-x).
    ExprPtr unary() {
        ExprPtr e = unary_operand();
        while (is_punct(u"^")) {
            const Token& t = next();
            e = binary(Op::Pow, std::move(e), unary_operand(), t);
        }
        return e;
    }

    ExprPtr primary() {
        const Token& t = peek();
        auto e = std::make_unique<Expr>();
        e->line = t.line;
        e->column = t.column;
        switch (t.kind) {
        case Tk::Number:
        case Tk::String:
        case Tk::Date:
            next();
            e->kind = ExprKind::Literal;
            e->value = t.value;
            return e;
        case Tk::Punct:
            if (t.text == u"(") {
                next();
                e->kind = ExprKind::Paren;
                e->a = expr();
                expect_punct(u")", cerr::ExpectedRParen);
                return postfix_value(std::move(e));
            }
            if (t.text == u".") {
                next();
                e->kind = ExprKind::WithMember;
                e->name = member_name();
                return postfix_value(std::move(e));
            }
            fail(cerr::Syntax, t);
        case Tk::Ident:
            if (!t.bracketed) {
                switch (t.kw) {
                case Kw::True: next(); e->kind = ExprKind::Literal; e->value = Value::boolean(true); e->value.literal = true; return e;
                case Kw::False: next(); e->kind = ExprKind::Literal; e->value = Value::boolean(false); e->value.literal = true; return e;
                case Kw::Empty: next(); e->kind = ExprKind::Literal; e->value = Value::empty(); e->value.literal = true; return e;
                case Kw::Null: next(); e->kind = ExprKind::Literal; e->value = Value::null(); e->value.literal = true; return e;
                case Kw::Nothing: next(); e->kind = ExprKind::Nothing; return e;
                case Kw::Me: next(); e->kind = ExprKind::Me; return postfix_value(std::move(e));
                case Kw::New: {
                    next();
                    e->kind = ExprKind::New;
                    e->name = name();
                    return e;
                }
                default:
                    if (reserved(t.kw)) fail(cerr::Syntax, t);
                    break;
                }
            }
            next();
            e->kind = ExprKind::Name;
            e->name = t.text;
            return postfix_value(std::move(e));
        default:
            fail(cerr::Syntax, t);
        }
    }

    ExprPtr postfix_value(ExprPtr e) {
        const bool saved = last_call_parens_;
        const usize saved_pos = last_paren_pos_;
        ExprPtr r = postfix(std::move(e));
        last_call_parens_ = saved;
        last_paren_pos_ = saved_pos;
        return r;
    }

    std::vector<Token> t_;
    usize i_{0};
    std::shared_ptr<Program> prog_;
    Ctx cur_ctx_{Ctx::Global};
    bool in_proc_{false};
    bool in_class_{false};
    int for_depth_{0}, do_depth_{0}, with_depth_{0};
    bool last_call_parens_{false};
    usize last_paren_pos_{0};
    std::unordered_set<std::u16string> globals_;
    std::unordered_set<std::u16string> locals_;
};

std::vector<std::u16string> split_lines(std::u16string_view src) {
    std::vector<std::u16string> lines;
    std::u16string cur;
    for (usize i = 0; i < src.size(); ++i) {
        const char16_t c = src[i];
        if (c == u'\r' || c == u'\n') {
            lines.push_back(cur);
            cur.clear();
            if (c == u'\r' && i + 1 < src.size() && src[i + 1] == u'\n') ++i;
            continue;
        }
        cur.push_back(c);
    }
    lines.push_back(cur);
    return lines;
}

}  // namespace

std::shared_ptr<Program> parse_program(std::u16string_view source, u32 first_line, u64 context) {
    auto prog = std::make_shared<Program>();
    prog->first_line = first_line;
    prog->context = context;
    prog->lines = split_lines(source);
    try {
        Lexer lex(source, first_line);
        Parser p(lex.run(), prog);
        p.program();
        for (auto& proc : prog->procs) proc->option_explicit = prog->option_explicit;
        for (auto& cls : prog->classes)
            for (auto& proc : cls->procs) proc->option_explicit = prog->option_explicit;
    } catch (ScriptError& e) {
        e.context = context;
        if (e.line >= first_line && e.line - first_line < prog->lines.size()) e.line_text = prog->lines[e.line - first_line];
        throw;
    }
    return prog;
}

std::shared_ptr<Program> parse_expression(std::u16string_view source, u32 first_line, u64 context, ExprPtr& out) {
    auto prog = std::make_shared<Program>();
    prog->first_line = first_line;
    prog->context = context;
    prog->lines = split_lines(source);
    try {
        Lexer lex(source, first_line);
        Parser p(lex.run(), prog);
        out = p.expression_only();
    } catch (ScriptError& e) {
        e.context = context;
        if (e.line >= first_line && e.line - first_line < prog->lines.size()) e.line_text = prog->lines[e.line - first_line];
        throw;
    }
    return prog;
}

}  // namespace vitreo::winapi::vbscript
