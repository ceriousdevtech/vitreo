// SPDX-License-Identifier: LGPL-2.1-only
/// @file vbs_regexp.cpp
/// @brief VBScript's RegExp object (VBScript 5.5 "Regular Expression (RegExp)
/// Object", "Match Object", "Matches Collection", "SubMatches Collection"):
/// the pattern language of JScript 5.5, compiled to a backtracking program
/// run with an explicit stack (no host recursion per character).
///
/// Measured with cscript (tools/oracle_probe/vbscript/scripts/regexp.vbs):
/// TypeName of the objects, $0 $& $$ $` $' $n and $nn in Replace, a missing
/// group's SubMatch is Empty, empty matches advance by one, MultiLine ^ and
/// $ treat CR and LF as line ends, '.' does not match LF, pattern errors
/// (5017 5018 5019 5020 5021) are raised when the pattern is first used.

#include "winapi/script/vbscript/vbs_engine.hpp"
#include "winapi/script/vbscript/vbs_hostobj.hpp"

#include <vitreo/case_fold.hpp>

#include <limits>

namespace vitreo::winapi::vbscript {

namespace {

// ---- compiler ---------------------------------------------------------------------

enum class In : u8 { Char, Any, Class, Split, Jmp, Save, Bol, Eol, WordB, NotWordB, Backref, Look, Mark, Check, Match };

struct Range {
    char16_t lo, hi;
};
struct CharClass {
    std::vector<Range> ranges;
    bool negated{false};
};

struct Inst {
    In op{In::Match};
    char16_t c{0};
    int x{0}, y{0};   ///< Split targets / Jmp target / Save slot / Class index / Look program / loop register
    bool negate{false};
};

struct Program {
    std::vector<Inst> code;
};

struct Compiled {
    std::vector<Program> programs;  ///< [0] is the pattern; lookaheads follow
    std::vector<CharClass> classes;
    int groups{0};
    int loops{0};
};

struct Node;
using NodeP = std::unique_ptr<Node>;
struct Node {
    enum Kind { Empty, Char, Any, Class, Seq, Alt, Group, NonCap, Repeat, Bol, Eol, WordB, NotWordB, Backref, Look } kind{Empty};
    char16_t c{0};
    int cls{0};
    int group{0};
    int min{0}, max{0};  ///< max < 0: unbounded
    bool lazy{false};
    bool negate{false};
    std::vector<NodeP> kids;
};

class RegexParser {
public:
    RegexParser(std::u16string_view p, Compiled& out) : p_(p), out_(out) {}

    NodeP parse() {
        NodeP n = alternation();
        if (i_ < p_.size()) {
            if (p_[i_] == u')') raise(err::RegExpSyntax);
            raise(err::RegExpSyntax);
        }
        return n;
    }

private:
    [[nodiscard]] bool more() const { return i_ < p_.size(); }

    NodeP alternation() {
        NodeP first = sequence();
        if (!more() || p_[i_] != u'|') return first;
        auto alt = std::make_unique<Node>();
        alt->kind = Node::Alt;
        alt->kids.push_back(std::move(first));
        while (more() && p_[i_] == u'|') {
            ++i_;
            alt->kids.push_back(sequence());
        }
        return alt;
    }

    NodeP sequence() {
        auto seq = std::make_unique<Node>();
        seq->kind = Node::Seq;
        while (more() && p_[i_] != u'|' && p_[i_] != u')') {
            NodeP atom_node = atom();
            atom_node = quantifier(std::move(atom_node));
            seq->kids.push_back(std::move(atom_node));
        }
        return seq;
    }

    bool parse_braces(int& mn, int& mx) {
        // {n}, {n,}, {n,m}; anything else is a literal '{'.
        usize j = i_ + 1;
        auto num = [&](int& v) {
            usize s = j;
            long long acc = 0;
            while (j < p_.size() && p_[j] >= u'0' && p_[j] <= u'9') {
                acc = acc * 10 + (p_[j] - u'0');
                if (acc > 100000) acc = 100000;
                ++j;
            }
            v = static_cast<int>(acc);
            return j > s;
        };
        if (!num(mn)) return false;
        if (j < p_.size() && p_[j] == u'}') {
            mx = mn;
            i_ = j + 1;
            return true;
        }
        if (j >= p_.size() || p_[j] != u',') return false;
        ++j;
        if (j < p_.size() && p_[j] == u'}') {
            mx = -1;
            i_ = j + 1;
            return true;
        }
        if (!num(mx)) return false;
        if (j >= p_.size() || p_[j] != u'}') return false;
        i_ = j + 1;
        if (mx < mn) raise(err::RegExpSyntax);
        return true;
    }

    NodeP quantifier(NodeP a) {
        for (;;) {
            if (!more()) return a;
            int mn = 0, mx = 0;
            const char16_t c = p_[i_];
            if (c == u'*') { mn = 0; mx = -1; ++i_; }
            else if (c == u'+') { mn = 1; mx = -1; ++i_; }
            else if (c == u'?') { mn = 0; mx = 1; ++i_; }
            else if (c == u'{') {
                const usize save = i_;
                if (!parse_braces(mn, mx)) {
                    i_ = save;
                    return a;
                }
            } else {
                return a;
            }
            if (a->kind == Node::Bol || a->kind == Node::Eol || a->kind == Node::WordB || a->kind == Node::NotWordB ||
                a->kind == Node::Look)
                raise(err::RegExpQuantifier);
            auto r = std::make_unique<Node>();
            r->kind = Node::Repeat;
            r->min = mn;
            r->max = mx;
            if (more() && p_[i_] == u'?') {
                r->lazy = true;
                ++i_;
            }
            r->kids.push_back(std::move(a));
            a = std::move(r);
            if (more() && (p_[i_] == u'*' || p_[i_] == u'+' || p_[i_] == u'?')) raise(err::RegExpQuantifier);
        }
    }

    static int hexv(char16_t c) {
        if (c >= u'0' && c <= u'9') return c - u'0';
        if (c >= u'a' && c <= u'f') return c - u'a' + 10;
        if (c >= u'A' && c <= u'F') return c - u'A' + 10;
        return -1;
    }

    /// An escape inside or outside a class that stands for one character.
    bool escaped_char(char16_t e, char16_t& out) {
        switch (e) {
        case u'n': out = u'\n'; return true;
        case u'r': out = u'\r'; return true;
        case u't': out = u'\t'; return true;
        case u'f': out = u'\f'; return true;
        case u'v': out = u'\v'; return true;
        case u'x':
            if (i_ + 1 < p_.size() && hexv(p_[i_]) >= 0 && hexv(p_[i_ + 1]) >= 0) {
                out = static_cast<char16_t>(hexv(p_[i_]) * 16 + hexv(p_[i_ + 1]));
                i_ += 2;
            } else {
                out = u'x';
            }
            return true;
        case u'u':
            if (i_ + 3 < p_.size() && hexv(p_[i_]) >= 0 && hexv(p_[i_ + 1]) >= 0 && hexv(p_[i_ + 2]) >= 0 &&
                hexv(p_[i_ + 3]) >= 0) {
                out = static_cast<char16_t>((hexv(p_[i_]) << 12) | (hexv(p_[i_ + 1]) << 8) | (hexv(p_[i_ + 2]) << 4) |
                                            hexv(p_[i_ + 3]));
                i_ += 4;
            } else {
                out = u'u';
            }
            return true;
        case u'c':
            if (more() && ((p_[i_] >= u'a' && p_[i_] <= u'z') || (p_[i_] >= u'A' && p_[i_] <= u'Z'))) {
                out = static_cast<char16_t>(p_[i_] % 32);
                ++i_;
            } else {
                out = u'c';
            }
            return true;
        default:
            out = e;
            return true;
        }
    }

    void class_escape(char16_t e, CharClass& cc) {
        switch (e) {
        case u'd': cc.ranges.push_back({u'0', u'9'}); return;
        case u'w':
            cc.ranges.push_back({u'a', u'z'});
            cc.ranges.push_back({u'A', u'Z'});
            cc.ranges.push_back({u'0', u'9'});
            cc.ranges.push_back({u'_', u'_'});
            return;
        case u's':
            cc.ranges.push_back({u' ', u' '});
            cc.ranges.push_back({u'\t', u'\r'});  // \t \n \v \f \r
            return;
        default: break;
        }
    }

    static CharClass complement(const CharClass& in) {
        CharClass out;
        std::vector<Range> r = in.ranges;
        std::sort(r.begin(), r.end(), [](const Range& a, const Range& b) { return a.lo < b.lo; });
        u32 next = 0;
        for (const Range& x : r) {
            if (x.lo > next) out.ranges.push_back({static_cast<char16_t>(next), static_cast<char16_t>(x.lo - 1)});
            next = std::max<u32>(next, static_cast<u32>(x.hi) + 1);
        }
        if (next <= 0xFFFF) out.ranges.push_back({static_cast<char16_t>(next), u'\xFFFF'});
        return out;
    }

    int add_class(CharClass cc) {
        out_.classes.push_back(std::move(cc));
        return static_cast<int>(out_.classes.size() - 1);
    }

    NodeP char_node(char16_t c) {
        auto n = std::make_unique<Node>();
        n->kind = Node::Char;
        n->c = c;
        return n;
    }

    NodeP class_node(CharClass cc) {
        auto n = std::make_unique<Node>();
        n->kind = Node::Class;
        n->cls = add_class(std::move(cc));
        return n;
    }

    NodeP bracket() {
        ++i_;  // '['
        CharClass cc;
        if (more() && p_[i_] == u'^') {
            cc.negated = true;
            ++i_;
        }
        bool first = true;
        for (;;) {
            if (!more()) raise(err::RegExpBracket);
            char16_t c = p_[i_];
            if (c == u']' && !first) {
                ++i_;
                break;
            }
            first = false;
            bool is_set = false;
            char16_t lo;
            if (c == u'\\') {
                ++i_;
                if (!more()) raise(err::RegExpSyntax);
                const char16_t e = p_[i_++];
                if (e == u'd' || e == u'w' || e == u's') {
                    class_escape(e, cc);
                    is_set = true;
                } else if (e == u'D' || e == u'W' || e == u'S') {
                    CharClass tmp;
                    class_escape(static_cast<char16_t>(e + 32), tmp);
                    for (const Range& r : complement(tmp).ranges) cc.ranges.push_back(r);
                    is_set = true;
                } else if (e == u'b') {
                    lo = u'\b';
                } else if (e >= u'0' && e <= u'7') {
                    int v = e - u'0';
                    for (int k = 0; k < 2 && more() && p_[i_] >= u'0' && p_[i_] <= u'7'; ++k) v = v * 8 + (p_[i_++] - u'0');
                    lo = static_cast<char16_t>(v);
                } else {
                    (void)escaped_char(e, lo);
                }
                if (is_set) continue;
            } else {
                lo = c;
                ++i_;
            }
            if (i_ + 1 < p_.size() && p_[i_] == u'-' && p_[i_ + 1] != u']') {
                ++i_;
                char16_t hi = p_[i_];
                if (hi == u'\\') {
                    ++i_;
                    if (!more()) raise(err::RegExpSyntax);
                    const char16_t e = p_[i_++];
                    (void)escaped_char(e, hi);
                } else {
                    ++i_;
                }
                if (hi < lo) raise(err::RegExpRange);
                cc.ranges.push_back({lo, hi});
            } else {
                cc.ranges.push_back({lo, lo});
            }
        }
        return class_node(std::move(cc));
    }

    NodeP atom() {
        const char16_t c = p_[i_];
        switch (c) {
        case u'^': {
            ++i_;
            auto n = std::make_unique<Node>();
            n->kind = Node::Bol;
            return n;
        }
        case u'$': {
            ++i_;
            auto n = std::make_unique<Node>();
            n->kind = Node::Eol;
            return n;
        }
        case u'.': {
            ++i_;
            auto n = std::make_unique<Node>();
            n->kind = Node::Any;
            return n;
        }
        case u'[':
            return bracket();
        case u'(': {
            ++i_;
            auto n = std::make_unique<Node>();
            if (i_ + 1 < p_.size() && p_[i_] == u'?') {
                const char16_t k = p_[i_ + 1];
                i_ += 2;
                if (k == u':') n->kind = Node::NonCap;
                else if (k == u'=' || k == u'!') {
                    n->kind = Node::Look;
                    n->negate = k == u'!';
                } else {
                    raise(err::RegExpSyntax);
                }
            } else {
                n->kind = Node::Group;
                n->group = ++out_.groups;
            }
            n->kids.push_back(alternation());
            if (!more() || p_[i_] != u')') raise(err::RegExpParen);
            ++i_;
            return n;
        }
        case u')':
            raise(err::RegExpSyntax);
        case u'*': case u'+': case u'?':
            raise(err::RegExpQuantifier);
        case u'{': {
            int mn, mx;
            const usize save = i_;
            if (parse_braces(mn, mx)) raise(err::RegExpQuantifier);
            i_ = save + 1;
            return char_node(u'{');
        }
        case u'\\': {
            ++i_;
            if (!more()) raise(err::RegExpSyntax);
            const char16_t e = p_[i_++];
            switch (e) {
            case u'b': case u'B': {
                auto n = std::make_unique<Node>();
                n->kind = e == u'b' ? Node::WordB : Node::NotWordB;
                return n;
            }
            case u'd': case u'w': case u's': {
                CharClass cc;
                class_escape(e, cc);
                return class_node(std::move(cc));
            }
            case u'D': case u'W': case u'S': {
                CharClass cc;
                class_escape(static_cast<char16_t>(e + 32), cc);
                cc.negated = true;
                return class_node(std::move(cc));
            }
            default: break;
            }
            if (e >= u'1' && e <= u'9') {
                // \n is a back reference when that many groups exist (or
                // will: counted over the whole pattern), else octal.
                int v = e - u'0';
                usize j = i_;
                while (j < p_.size() && p_[j] >= u'0' && p_[j] <= u'9' && v * 10 + (p_[j] - u'0') <= total_groups())
                    v = v * 10 + (p_[j++] - u'0');
                if (v <= total_groups()) {
                    i_ = j;
                    auto n = std::make_unique<Node>();
                    n->kind = Node::Backref;
                    n->group = v;
                    return n;
                }
                if (e <= u'7') {
                    int o = e - u'0';
                    for (int k = 0; k < 2 && more() && p_[i_] >= u'0' && p_[i_] <= u'7'; ++k) o = o * 8 + (p_[i_++] - u'0');
                    return char_node(static_cast<char16_t>(o));
                }
                return char_node(e);
            }
            if (e == u'0') {
                int o = 0;
                for (int k = 0; k < 2 && more() && p_[i_] >= u'0' && p_[i_] <= u'7'; ++k) o = o * 8 + (p_[i_++] - u'0');
                return char_node(static_cast<char16_t>(o));
            }
            char16_t ch;
            (void)escaped_char(e, ch);
            return char_node(ch);
        }
        default:
            ++i_;
            return char_node(c);
        }
    }

    int total_groups() {
        if (total_ < 0) {
            total_ = 0;
            for (usize k = 0; k < p_.size(); ++k) {
                if (p_[k] == u'\\') {
                    ++k;
                    continue;
                }
                if (p_[k] == u'[') {
                    for (++k; k < p_.size() && p_[k] != u']'; ++k)
                        if (p_[k] == u'\\') ++k;
                    continue;
                }
                if (p_[k] == u'(' && !(k + 1 < p_.size() && p_[k + 1] == u'?')) ++total_;
            }
        }
        return total_;
    }

    std::u16string_view p_;
    usize i_{0};
    Compiled& out_;
    int total_{-1};
};

class Emitter {
public:
    explicit Emitter(Compiled& c) : c_(c) {}

    int program(const Node& n) {
        const int idx = static_cast<int>(c_.programs.size());
        c_.programs.emplace_back();
        std::vector<Inst> code;
        emit(n, code);
        code.push_back({In::Match});
        c_.programs[static_cast<usize>(idx)].code = std::move(code);
        return idx;
    }

private:
    void emit(const Node& n, std::vector<Inst>& code) {
        switch (n.kind) {
        case Node::Empty: break;
        case Node::Char: code.push_back({In::Char, n.c}); break;
        case Node::Any: code.push_back({In::Any}); break;
        case Node::Class: { Inst i{In::Class}; i.x = n.cls; code.push_back(i); break; }
        case Node::Seq: for (const auto& k : n.kids) emit(*k, code); break;
        case Node::Alt: {
            std::vector<int> jumps;
            for (usize k = 0; k < n.kids.size(); ++k) {
                if (k + 1 < n.kids.size()) {
                    const int split = static_cast<int>(code.size());
                    code.push_back({In::Split});
                    code[static_cast<usize>(split)].x = split + 1;
                    emit(*n.kids[k], code);
                    jumps.push_back(static_cast<int>(code.size()));
                    code.push_back({In::Jmp});
                    code[static_cast<usize>(split)].y = static_cast<int>(code.size());
                } else {
                    emit(*n.kids[k], code);
                }
            }
            for (int j : jumps) code[static_cast<usize>(j)].x = static_cast<int>(code.size());
            break;
        }
        case Node::Group: {
            Inst s{In::Save};
            s.x = n.group * 2;
            code.push_back(s);
            emit(*n.kids[0], code);
            Inst e{In::Save};
            e.x = n.group * 2 + 1;
            code.push_back(e);
            break;
        }
        case Node::NonCap: emit(*n.kids[0], code); break;
        case Node::Bol: code.push_back({In::Bol}); break;
        case Node::Eol: code.push_back({In::Eol}); break;
        case Node::WordB: code.push_back({In::WordB}); break;
        case Node::NotWordB: code.push_back({In::NotWordB}); break;
        case Node::Backref: { Inst i{In::Backref}; i.x = n.group; code.push_back(i); break; }
        case Node::Look: {
            Inst i{In::Look};
            i.negate = n.negate;
            i.x = program(*n.kids[0]);
            code.push_back(i);
            break;
        }
        case Node::Repeat: {
            const Node& body = *n.kids[0];
            // Clear the captures inside the body on every iteration (JS).
            for (int k = 0; k < n.min; ++k) emit(body, code);
            if (n.max < 0) {
                // L: Split body, out ; Mark r ; body ; Check r ; Jmp L
                const int reg = c_.loops++;
                const int l = static_cast<int>(code.size());
                code.push_back({In::Split});
                Inst m{In::Mark};
                m.x = reg;
                code.push_back(m);
                emit(body, code);
                Inst ck{In::Check};
                ck.x = reg;
                code.push_back(ck);
                Inst j{In::Jmp};
                j.x = l;
                code.push_back(j);
                const int out = static_cast<int>(code.size());
                if (n.lazy) {
                    code[static_cast<usize>(l)].x = out;
                    code[static_cast<usize>(l)].y = l + 1;
                } else {
                    code[static_cast<usize>(l)].x = l + 1;
                    code[static_cast<usize>(l)].y = out;
                }
            } else {
                std::vector<int> splits;
                for (int k = n.min; k < n.max; ++k) {
                    splits.push_back(static_cast<int>(code.size()));
                    code.push_back({In::Split});
                    emit(body, code);
                }
                const int out = static_cast<int>(code.size());
                for (int s : splits) {
                    if (n.lazy) {
                        code[static_cast<usize>(s)].x = out;
                        code[static_cast<usize>(s)].y = s + 1;
                    } else {
                        code[static_cast<usize>(s)].x = s + 1;
                        code[static_cast<usize>(s)].y = out;
                    }
                }
            }
            break;
        }
        }
    }

    Compiled& c_;
};

// ---- matcher --------------------------------------------------------------------

class Matcher {
public:
    Matcher(const Compiled& c, std::u16string_view s, bool icase, bool multiline)
        : c_(c), s_(s), icase_(icase), multi_(multiline) {}

    /// Match program @p prog at @p pos; @p caps receives the group spans.
    bool run(int prog, usize pos, std::vector<i64>& caps, usize& end) {
        struct State {
            int pc;
            usize pos;
            std::vector<i64> caps;
            std::vector<i64> marks;
        };
        std::vector<State> stack;
        stack.push_back({0, pos, caps, std::vector<i64>(static_cast<usize>(c_.loops), -1)});
        const auto& code = c_.programs[static_cast<usize>(prog)].code;
        u64 steps = 0;
        while (!stack.empty()) {
            State st = std::move(stack.back());
            stack.pop_back();
            for (;;) {
                if (++steps > 50000000ull) return false;
                const Inst& in = code[static_cast<usize>(st.pc)];
                bool ok = true;
                switch (in.op) {
                case In::Match:
                    caps = std::move(st.caps);
                    end = st.pos;
                    return true;
                case In::Char:
                    ok = st.pos < s_.size() && eq(s_[st.pos], in.c);
                    if (ok) { ++st.pos; ++st.pc; }
                    break;
                case In::Any:
                    ok = st.pos < s_.size() && s_[st.pos] != u'\n';
                    if (ok) { ++st.pos; ++st.pc; }
                    break;
                case In::Class:
                    ok = st.pos < s_.size() && in_class(c_.classes[static_cast<usize>(in.x)], s_[st.pos]);
                    if (ok) { ++st.pos; ++st.pc; }
                    break;
                case In::Split:
                    stack.push_back({in.y, st.pos, st.caps, st.marks});
                    st.pc = in.x;
                    break;
                case In::Jmp:
                    st.pc = in.x;
                    break;
                case In::Save:
                    st.caps[static_cast<usize>(in.x)] = static_cast<i64>(st.pos);
                    ++st.pc;
                    break;
                case In::Mark:
                    st.marks[static_cast<usize>(in.x)] = static_cast<i64>(st.pos);
                    ++st.pc;
                    break;
                case In::Check:
                    // A loop iteration that consumed nothing ends the loop.
                    ok = st.marks[static_cast<usize>(in.x)] != static_cast<i64>(st.pos);
                    if (ok) ++st.pc;
                    break;
                case In::Bol:
                    ok = st.pos == 0 || (multi_ && (s_[st.pos - 1] == u'\n' || s_[st.pos - 1] == u'\r'));
                    if (ok) ++st.pc;
                    break;
                case In::Eol:
                    ok = st.pos == s_.size() || (multi_ && (s_[st.pos] == u'\n' || s_[st.pos] == u'\r'));
                    if (ok) ++st.pc;
                    break;
                case In::WordB:
                case In::NotWordB: {
                    const bool a = st.pos > 0 && word(s_[st.pos - 1]);
                    const bool b = st.pos < s_.size() && word(s_[st.pos]);
                    ok = (a != b) == (in.op == In::WordB);
                    if (ok) ++st.pc;
                    break;
                }
                case In::Backref: {
                    const i64 b = st.caps[static_cast<usize>(in.x * 2)], e = st.caps[static_cast<usize>(in.x * 2 + 1)];
                    if (b < 0 || e < 0) {
                        ++st.pc;  // an unset group matches empty
                        break;
                    }
                    const usize len = static_cast<usize>(e - b);
                    ok = st.pos + len <= s_.size();
                    for (usize k = 0; ok && k < len; ++k) ok = eq(s_[st.pos + k], s_[static_cast<usize>(b) + k]);
                    if (ok) {
                        st.pos += len;
                        ++st.pc;
                    }
                    break;
                }
                case In::Look: {
                    std::vector<i64> sub = st.caps;
                    usize e = 0;
                    Matcher m(c_, s_, icase_, multi_);
                    const bool found = m.run(in.x, st.pos, sub, e);
                    ok = found != in.negate;
                    if (ok) {
                        if (found) st.caps = std::move(sub);
                        ++st.pc;
                    }
                    break;
                }
                }
                if (!ok) break;
            }
        }
        return false;
    }

private:
    [[nodiscard]] bool eq(char16_t a, char16_t b) const {
        if (a == b) return true;
        return icase_ && rtl_upcase(a) == rtl_upcase(b);
    }
    [[nodiscard]] static bool word(char16_t c) {
        return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9') || c == u'_';
    }
    [[nodiscard]] bool in_class(const CharClass& cc, char16_t c) const {
        bool hit = false;
        for (const Range& r : cc.ranges) {
            if (c >= r.lo && c <= r.hi) { hit = true; break; }
            if (icase_) {
                const char16_t u = rtl_upcase(c);
                const char16_t l = static_cast<char16_t>(lower(std::u16string(1, c))[0]);
                if ((u >= r.lo && u <= r.hi) || (l >= r.lo && l <= r.hi)) { hit = true; break; }
            }
        }
        return hit != cc.negated;
    }

    const Compiled& c_;
    std::u16string_view s_;
    bool icase_, multi_;
};

// ---- objects ----------------------------------------------------------------------

constexpr u16 kGet = DISPATCH_PROPERTYGET | DISPATCH_METHOD;

struct MatchData {
    std::u16string value;
    i64 first_index{0};
    std::vector<std::optional<std::u16string>> subs;
};

class SubMatchesEnum final : public Enumerator {
public:
    explicit SubMatchesEnum(std::vector<Value> items) : items_(std::move(items)) {}
    HRESULT next(Value& out) override {
        if (pos_ >= items_.size()) return hr::S_FALSE;
        out = items_[pos_++];
        return hr::S_OK;
    }

private:
    std::vector<Value> items_;
    usize pos_{0};
};

Value sub_value(const std::optional<std::u16string>& s) { return s ? Value::string(*s) : Value::empty(); }

ObjectRef make_submatches(std::shared_ptr<MatchData> m) {
    auto o = std::make_shared<HostObject>(u"ISubMatches");
    o->member(DISPID_VALUE, u"Item", kGet, [m](u16, Args& a, Value& r) {
        if (a.size() != 1) return hr::DISP_E_BADPARAMCOUNT;
        const i32 i = to_long(argument_value(a[0]), LocaleInfo::en_us());
        if (i < 0 || static_cast<usize>(i) >= m->subs.size()) raise(err::InvalidCall);
        r = sub_value(m->subs[static_cast<usize>(i)]);
        return hr::S_OK;
    });
    o->member(1, u"Count", kGet, [m](u16, Args&, Value& r) {
        r = Value::i4(static_cast<i32>(m->subs.size()));
        return hr::S_OK;
    }, 0);
    o->member(DISPID_NEWENUM, u"_NewEnum", kGet, [m](u16, Args&, Value& r) {
        std::vector<Value> items;
        for (auto& s : m->subs) items.push_back(sub_value(s));
        r.type = vt::Unknown;
        r.obj = std::make_shared<SubMatchesEnum>(std::move(items));
        return hr::S_OK;
    });
    return o;
}

ObjectRef make_match(std::shared_ptr<MatchData> m) {
    auto o = std::make_shared<HostObject>(u"IMatch2");
    o->member(DISPID_VALUE, u"Value", kGet, [m](u16, Args&, Value& r) {
        r = Value::string(m->value);
        return hr::S_OK;
    }, 0);
    o->member(10001, u"FirstIndex", kGet, [m](u16, Args&, Value& r) {
        r = Value::i4(static_cast<i32>(m->first_index));
        return hr::S_OK;
    }, 0);
    o->member(10002, u"Length", kGet, [m](u16, Args&, Value& r) {
        r = Value::i4(static_cast<i32>(m->value.size()));
        return hr::S_OK;
    }, 0);
    o->member(10003, u"SubMatches", kGet, [m](u16, Args&, Value& r) {
        r = Value::object(make_submatches(m));
        return hr::S_OK;
    }, 0);
    return o;
}

ObjectRef make_matches(std::vector<ObjectRef> list) {
    auto items = std::make_shared<std::vector<ObjectRef>>(std::move(list));
    auto o = std::make_shared<HostObject>(u"IMatchCollection2");
    o->member(DISPID_VALUE, u"Item", kGet, [items](u16, Args& a, Value& r) {
        if (a.size() != 1) return hr::DISP_E_BADPARAMCOUNT;
        const i32 i = to_long(argument_value(a[0]), LocaleInfo::en_us());
        if (i < 0 || static_cast<usize>(i) >= items->size()) raise(err::InvalidCall);
        r = Value::object((*items)[static_cast<usize>(i)]);
        return hr::S_OK;
    });
    o->member(1, u"Count", kGet, [items](u16, Args&, Value& r) {
        r = Value::i4(static_cast<i32>(items->size()));
        return hr::S_OK;
    }, 0);
    o->member(DISPID_NEWENUM, u"_NewEnum", kGet, [items](u16, Args&, Value& r) {
        std::vector<Value> vals;
        for (auto& m : *items) vals.push_back(Value::object(m));
        r.type = vt::Unknown;
        r.obj = std::make_shared<SubMatchesEnum>(std::move(vals));
        return hr::S_OK;
    });
    return o;
}

class RegExpObject final : public HostObject {
public:
    RegExpObject() : HostObject(u"IRegExp2") {
        member(10001, u"Pattern", kGet, [this](u16, Args&, Value& r) {
            r = Value::string(pattern_);
            return hr::S_OK;
        }, 0);
        member(10001, u"Pattern", DISPATCH_PROPERTYPUT, [this](u16, Args& a, Value&) {
            pattern_ = to_bstr(argument_value(a[a.size() - 1]), LocaleInfo::en_us());
            compiled_.reset();
            return hr::S_OK;
        });
        flag(10002, u"IgnoreCase", &icase_);
        flag(10003, u"Global", &global_);
        flag(10007, u"Multiline", &multi_);
        member(10004, u"Execute", DISPATCH_METHOD | DISPATCH_PROPERTYGET, [this](u16, Args& a, Value& r) {
            if (a.size() != 1) return hr::DISP_E_BADPARAMCOUNT;
            const std::u16string s = to_bstr(argument_value(a[0]), LocaleInfo::en_us());
            std::vector<ObjectRef> list;
            for_each_match(s, [&](std::shared_ptr<MatchData> m) {
                list.push_back(make_match(std::move(m)));
                return global_;
            });
            r = Value::object(make_matches(std::move(list)));
            return hr::S_OK;
        });
        member(10005, u"Test", DISPATCH_METHOD | DISPATCH_PROPERTYGET, [this](u16, Args& a, Value& r) {
            if (a.size() != 1) return hr::DISP_E_BADPARAMCOUNT;
            const std::u16string s = to_bstr(argument_value(a[0]), LocaleInfo::en_us());
            bool found = false;
            for_each_match(s, [&](std::shared_ptr<MatchData>) {
                found = true;
                return false;
            });
            r = Value::boolean(found);
            return hr::S_OK;
        });
        member(10006, u"Replace", DISPATCH_METHOD | DISPATCH_PROPERTYGET, [this](u16, Args& a, Value& r) {
            if (a.size() != 2) return hr::DISP_E_BADPARAMCOUNT;
            const std::u16string s = to_bstr(argument_value(a[0]), LocaleInfo::en_us());
            r = Value::string(replace(s, a[1]));
            return hr::S_OK;
        });
    }

private:
    void flag(i32 id, const char16_t* name, bool* field) {
        member(id, name, kGet, [field](u16, Args&, Value& r) {
            r = Value::boolean(*field);
            return hr::S_OK;
        }, 0);
        member(id, name, DISPATCH_PROPERTYPUT, [field](u16, Args& a, Value&) {
            *field = to_bool(argument_value(a[a.size() - 1]), LocaleInfo::en_us());
            return hr::S_OK;
        });
    }

    const Compiled& compiled() {
        if (!compiled_) {
            auto c = std::make_shared<Compiled>();
            RegexParser p(pattern_, *c);
            NodeP root = p.parse();
            // Program 0 is the pattern; Emitter appends lookaheads after.
            c->programs.clear();
            Emitter e(*c);
            (void)e.program(*root);
            compiled_ = c;
        }
        return *compiled_;
    }

    /// Calls @p fn per match until it returns false (or the input ends).
    template <typename Fn>
    void for_each_match(const std::u16string& s, Fn&& fn) {
        const Compiled& c = compiled();
        usize pos = 0;
        while (pos <= s.size()) {
            bool found = false;
            for (usize start = pos; start <= s.size(); ++start) {
                std::vector<i64> caps(static_cast<usize>(c.groups + 1) * 2, -1);
                usize end = 0;
                Matcher m(c, s, icase_, multi_);
                if (m.run(0, start, caps, end)) {
                    auto md = std::make_shared<MatchData>();
                    md->first_index = static_cast<i64>(start);
                    md->value = s.substr(start, end - start);
                    for (int g = 1; g <= c.groups; ++g) {
                        const i64 b = caps[static_cast<usize>(g * 2)], e = caps[static_cast<usize>(g * 2 + 1)];
                        if (b >= 0 && e >= b) md->subs.emplace_back(s.substr(static_cast<usize>(b), static_cast<usize>(e - b)));
                        else md->subs.emplace_back(std::nullopt);
                    }
                    found = true;
                    if (!fn(md)) return;
                    pos = end == start ? end + 1 : end;
                    break;
                }
            }
            if (!found) return;
        }
    }

    std::u16string replace(const std::u16string& s, const Value& rep) {
        const bool fn_rep = rep.is_object() && rep.obj;
        std::u16string with;
        if (!fn_rep) with = to_bstr(rep, LocaleInfo::en_us());
        std::u16string out;
        usize last = 0;
        for_each_match(s, [&](std::shared_ptr<MatchData> m) {
            const usize at = static_cast<usize>(m->first_index);
            out.append(s, last, at - last);
            if (fn_rep) {
                std::vector<Value> vals;
                vals.push_back(Value::string(m->value));
                for (auto& sub : m->subs) vals.push_back(sub ? Value::string(*sub) : Value::string(u""));
                vals.push_back(Value::i4(static_cast<i32>(m->first_index)));
                vals.push_back(Value::string(s));
                Args a;
                for (Value& v : vals) {
                    a.values.push_back(&v);
                    a.byref.push_back(false);
                }
                Value r;
                ExcepInfo ex;
                const HRESULT h = rep.obj->invoke(DISPID_VALUE, DISPATCH_METHOD, a, &r, ex);
                if (hr::failed(h)) raise(com_error(h, &ex));
                out += default_string(argument_value(r), LocaleInfo::en_us());
            } else {
                expand(with, *m, s, out);
            }
            last = at + m->value.size();
            return global_;
        });
        out.append(s, last, std::u16string::npos);
        return out;
    }

    static void expand(const std::u16string& with, const MatchData& m, const std::u16string& s, std::u16string& out) {
        const usize at = static_cast<usize>(m.first_index);
        for (usize i = 0; i < with.size(); ++i) {
            const char16_t c = with[i];
            if (c != u'$' || i + 1 >= with.size()) {
                out.push_back(c);
                continue;
            }
            const char16_t n = with[i + 1];
            if (n == u'$') { out.push_back(u'$'); ++i; continue; }
            if (n == u'&') { out += m.value; ++i; continue; }
            if (n == u'`') { out.append(s, 0, at); ++i; continue; }
            if (n == u'\'') { out.append(s, at + m.value.size(), std::u16string::npos); ++i; continue; }
            if (n >= u'0' && n <= u'9') {
                // $nn when that group exists, else $n, else literal.
                if (i + 2 < with.size() && with[i + 2] >= u'0' && with[i + 2] <= u'9') {
                    const int two = (n - u'0') * 10 + (with[i + 2] - u'0');
                    if (two >= 1 && static_cast<usize>(two) <= m.subs.size()) {
                        if (m.subs[static_cast<usize>(two - 1)]) out += *m.subs[static_cast<usize>(two - 1)];
                        i += 2;
                        continue;
                    }
                }
                const int one = n - u'0';
                if (one >= 1 && static_cast<usize>(one) <= m.subs.size()) {
                    if (m.subs[static_cast<usize>(one - 1)]) out += *m.subs[static_cast<usize>(one - 1)];
                    ++i;
                    continue;
                }
            }
            out.push_back(c);
        }
    }

    std::u16string pattern_;
    bool icase_{false}, global_{false}, multi_{false};
    std::shared_ptr<Compiled> compiled_;
};

}  // namespace

ObjectRef make_regexp() { return std::make_shared<RegExpObject>(); }

}  // namespace vitreo::winapi::vbscript
