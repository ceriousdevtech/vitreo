// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/system/sysprog/icacls/icacls.hpp"

#include <algorithm>
#include <cstring>

namespace vitreo::winapi::sysprog::icacls {

namespace {

// ---- Constants (winnt.h) -------------------------------------------------------

constexpr u8 ACCESS_ALLOWED = 0x0, ACCESS_DENIED = 0x1, SYSTEM_MANDATORY_LABEL = 0x11;
constexpr u8 OBJECT_INHERIT = 0x1, CONTAINER_INHERIT = 0x2, NO_PROPAGATE = 0x4, INHERIT_ONLY = 0x8, INHERITED = 0x10;
constexpr u16 SE_DACL_PRESENT = 0x4, SE_SACL_PRESENT = 0x10, SE_DACL_PROTECTED = 0x1000;
constexpr u32 SYNCHRONIZE = 0x100000;
constexpr u32 FILE_ALL = 0x1f01ff, MODIFY = 0x1301bf, READ_EXEC = 0x1200a9, READ = 0x120089, WRITE = 0x100116,
              DEL = 0x110000;
constexpr u32 GENERIC_READ = 0x80000000u, GENERIC_WRITE = 0x40000000u, GENERIC_EXECUTE = 0x20000000u,
              GENERIC_ALL = 0x10000000u;
constexpr u32 FILE_GENERIC_READ = 0x120089, FILE_GENERIC_WRITE = 0x120116, FILE_GENERIC_EXECUTE = 0x1200a0;
constexpr u32 FILE_ATTRIBUTE_DIRECTORY = 0x10, INVALID_ATTRIBUTES = 0xFFFFFFFFu;

constexpr u32 ERROR_INVALID_PARAMETER = 87, ERROR_BAD_ARGUMENTS = 160, ERROR_NONE_MAPPED = 1332;

// ---- Text helpers -----------------------------------------------------------------

Str widen(std::string_view s) { return Str(s.begin(), s.end()); }
char16_t lower(char16_t c) { return c >= u'A' && c <= u'Z' ? static_cast<char16_t>(c + 32) : c; }
bool iequals(const Str& a, std::u16string_view b) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i)
        if (lower(a[i]) != lower(b[i])) return false;
    return true;
}
bool istarts(const Str& a, std::u16string_view b) {
    return a.size() >= b.size() && iequals(a.substr(0, b.size()), b);
}
Str number(u64 v) { return widen(std::to_string(v)); }

// ---- Security descriptors and ACLs -----------------------------------------------

u16 le16(const Bytes& b, usize at) { return at + 2 <= b.size() ? static_cast<u16>(b[at] | (b[at + 1] << 8)) : 0; }
u32 le32(const Bytes& b, usize at) {
    return at + 4 <= b.size() ? static_cast<u32>(b[at] | (b[at + 1] << 8) | (b[at + 2] << 16) |
                                                 (static_cast<u32>(b[at + 3]) << 24))
                              : 0;
}
void put16(Bytes& b, usize at, u16 v) { b[at] = static_cast<u8>(v); b[at + 1] = static_cast<u8>(v >> 8); }
void put32(Bytes& b, usize at, u32 v) { for (int i = 0; i < 4; ++i) b[at + i] = static_cast<u8>(v >> (8 * i)); }

/// The SID bytes starting at @p at (8 + 4 * SubAuthorityCount, clipped).
Bytes sid_at(const Bytes& b, usize at, usize end) {
    if (at + 8 > end) return {};
    const usize len = std::min<usize>(8 + 4u * b[at + 1], end - at);
    return Bytes(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + len));
}

struct Ace {
    u8 type = 0;
    u8 flags = 0;
    u32 mask = 0;
    Bytes sid;  ///< read at offset 8 whatever the type (as Windows' icacls does)
    Bytes raw;  ///< the whole ACE, kept for types icacls does not rebuild
    [[nodiscard]] bool basic() const { return type == ACCESS_ALLOWED || type == ACCESS_DENIED; }
    [[nodiscard]] bool inherited() const { return (flags & INHERITED) != 0; }
};

struct Acl {
    bool present = false;  ///< false: a NULL ACL
    u8 revision = 2;
    std::vector<Ace> aces;
};

Acl parse_acl(const Bytes& b, usize at) {
    Acl acl;
    if (at == 0 || at + 8 > b.size()) return acl;
    acl.present = true;
    acl.revision = b[at];
    const u16 count = le16(b, at + 4);
    usize p = at + 8;
    for (u16 i = 0; i < count && p + 4 <= b.size(); ++i) {
        const u16 size = le16(b, p + 2);
        if (size < 8 || p + size > b.size()) break;
        Ace ace;
        ace.type = b[p];
        ace.flags = b[p + 1];
        ace.mask = le32(b, p + 4);
        ace.sid = sid_at(b, p + 8, p + size);
        ace.raw.assign(b.begin() + static_cast<std::ptrdiff_t>(p), b.begin() + static_cast<std::ptrdiff_t>(p + size));
        acl.aces.push_back(std::move(ace));
        p += size;
    }
    return acl;
}

Bytes build_acl(const std::vector<Ace>& aces, u8 revision) {
    Bytes out(8, 0);
    for (const Ace& a : aces) {
        Bytes ace;
        if (a.basic() || a.type == SYSTEM_MANDATORY_LABEL) {
            ace.assign(8, 0);
            ace[0] = a.type;
            ace[1] = a.flags;
            put32(ace, 4, a.mask);
            ace.insert(ace.end(), a.sid.begin(), a.sid.end());
            put16(ace, 2, static_cast<u16>(ace.size()));
        } else {
            ace = a.raw;
            ace[1] = a.flags;
        }
        out.insert(out.end(), ace.begin(), ace.end());
    }
    out[0] = std::max<u8>(revision, 2);
    put16(out, 2, static_cast<u16>(out.size()));
    put16(out, 4, static_cast<u16>(aces.size()));
    return out;
}

struct Descriptor {
    u16 control = 0;
    Bytes owner;
    Acl dacl;
    Acl sacl;
};

Descriptor parse_sd(const Bytes& b) {
    Descriptor d;
    d.control = le16(b, 2);
    const u32 owner = le32(b, 4), sacl = le32(b, 12), dacl = le32(b, 16);
    if (owner != 0) d.owner = sid_at(b, owner, b.size());
    if ((d.control & SE_DACL_PRESENT) != 0) d.dacl = parse_acl(b, dacl);
    if ((d.control & SE_SACL_PRESENT) != 0) d.sacl = parse_acl(b, sacl);
    return d;
}

// ---- Rights -----------------------------------------------------------------------

struct Named {
    const char* name;
    u32 bits;
};
constexpr Named kSimple[] = {{"F", FILE_ALL}, {"M", MODIFY}, {"RX", READ_EXEC}, {"R", READ}, {"W", WRITE}, {"D", DEL}};
constexpr Named kSpecific[] = {{"DE", 0x10000},       {"RC", 0x20000},       {"WDAC", 0x40000},
                               {"WO", 0x80000},       {"S", 0x100000},       {"AS", 0x1000000},
                               {"MA", 0x2000000},     {"GR", GENERIC_READ},  {"GW", GENERIC_WRITE},
                               {"GE", GENERIC_EXECUTE}, {"GA", GENERIC_ALL}, {"RD", 0x1},
                               {"WD", 0x2},           {"AD", 0x4},           {"REA", 0x8},
                               {"WEA", 0x10},         {"X", 0x20},           {"DC", 0x40},
                               {"RA", 0x80},          {"WA", 0x100}};
// What a listing names bit by bit, in order (measured: AS, MA and the generic
// bits never show; "Rc" is spelled so).
constexpr Named kShown[] = {{"DE", 0x10000}, {"Rc", 0x20000}, {"WDAC", 0x40000}, {"WO", 0x80000},
                            {"S", 0x100000}, {"RD", 0x1},     {"WD", 0x2},       {"AD", 0x4},
                            {"REA", 0x8},    {"WEA", 0x10},   {"X", 0x20},       {"DC", 0x40},
                            {"RA", 0x80},    {"WA", 0x100}};

u32 map_generic(u32 m) {
    u32 out = m & ~(GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | GENERIC_ALL);
    if (m & GENERIC_READ) out |= FILE_GENERIC_READ;
    if (m & GENERIC_WRITE) out |= FILE_GENERIC_WRITE;
    if (m & GENERIC_EXECUTE) out |= FILE_GENERIC_EXECUTE;
    if (m & GENERIC_ALL) out |= FILE_ALL;
    return out;
}

bool simple_right(const Str& t, u32& mask) {
    for (const Named& n : kSimple)
        if (iequals(t, widen(n.name))) { mask = n.bits; return true; }
    return false;
}
bool specific_right(const Str& t, u32& mask) {
    for (const Named& n : kSpecific)
        if (iequals(t, widen(n.name))) { mask = n.bits; return true; }
    return false;
}

// ---- Output -------------------------------------------------------------------------

class Out {
public:
    explicit Out(IcaclsHost& h) : h_(h), console_(h.stdout_is_console()) {}
    void out(const Str& text) {
        if (console_) h_.write_console(text);
        else h_.write_bytes(1, h_.to_acp(text));
    }
    void err(const Str& text) { h_.write_bytes(2, h_.to_acp(text)); }

private:
    IcaclsHost& h_;
    bool console_;
};

Str usage_text() {
    // Vitreo's own wording of icacls' syntax (see the header).
    static const char* const kLines[] = {
        "",
        "ICACLS name /save aclfile [/T] [/C] [/L] [/Q]",
        "    Saves the DACLs of the matching files and folders to aclfile.",
        "ICACLS directory [/substitute SidOld SidNew [...]] /restore aclfile [/C] [/L] [/Q]",
        "    Applies the DACLs saved in aclfile to the files in directory.",
        "ICACLS name /setowner user [/T] [/C] [/L] [/Q]",
        "ICACLS name /findsid Sid [/T] [/C] [/L] [/Q]",
        "ICACLS name /verify [/T] [/C] [/L] [/Q]",
        "ICACLS name /reset [/T] [/C] [/L] [/Q]",
        "ICACLS name [/grant[:r] Sid:perm[...]] [/deny Sid:perm [...]]",
        "       [/remove[:g|:d]] Sid[...]] [/T] [/C] [/L] [/Q]",
        "       [/setintegritylevel [(OI)(CI)]L|M|H[...]] [/inheritance:e|d|r]",
        "",
        "    Sid: an account name, or * followed by a SID string.",
        "    perm: [(OI)(CI)(IO)(NP)] then one of F M RX R W D, or a parenthesized",
        "        comma list of DE RC WDAC WO S AS MA GR GW GE GA RD WD AD REA WEA",
        "        X DC RA WA.",
        "    /T  also the files and directories below the named directories.",
        "    /C  continue after file errors.",
        "    /L  act on a symbolic link itself.",
        "    /Q  no success messages.",
        "",
    };
    Str t;
    for (const char* l : kLines) t += widen(l) + u"\r\n";
    return t;
}

// ---- Arguments ------------------------------------------------------------------------

enum class OpKind { Grant, GrantReplace, Deny, Remove, RemoveGrant, RemoveDeny, InheritE, InheritD, InheritR, Reset, Label };

struct Op {
    OpKind kind;
    Str arg;  ///< the account argument as typed (for messages)
    Str account;
    u8 flags = 0;
    u32 mask = 0;
    Bytes sid;
};

enum class Mode { Show, Edit, SetOwner, FindSid, Verify, Save, Restore };

struct Options {
    Str name;
    Mode mode = Mode::Show;
    std::vector<Op> ops;
    Str owner_arg, findsid_arg, save_file, restore_file;
    std::vector<std::pair<Str, Str>> substitutes;
    bool recurse = false, cont = false, link = false, quiet = false;
};

/// Split "Account:perm" at its last colon.
bool split_grant(const Str& arg, Str& account, Str& perm) {
    const usize colon = arg.rfind(u':');
    if (colon == Str::npos) return false;
    account = arg.substr(0, colon);
    perm = arg.substr(colon + 1);
    return true;
}

}  // namespace

bool parse_perm(const Str& text, u8& flags, u32& mask) {
    flags = 0;
    mask = 0;
    usize i = 0;
    // Inheritance groups first.
    while (i < text.size() && text[i] == u'(') {
        const usize close = text.find(u')', i);
        if (close == Str::npos) return false;
        const Str g = text.substr(i + 1, close - i - 1);
        u8 f = 0;
        if (iequals(g, u"OI")) f = OBJECT_INHERIT;
        else if (iequals(g, u"CI")) f = CONTAINER_INHERIT;
        else if (iequals(g, u"IO")) f = INHERIT_ONLY;
        else if (iequals(g, u"NP")) f = NO_PROPAGATE;
        else break;  // the rights list
        flags |= f;
        i = close + 1;
    }
    if (i >= text.size()) return false;
    if (text[i] == u'(') {
        const usize close = text.find(u')', i);
        if (close == Str::npos || close != text.size() - 1 || close == i + 1) return false;
        const Str list = text.substr(i + 1, close - i - 1);
        usize s = 0;
        while (s <= list.size()) {
            usize e = list.find(u',', s);
            if (e == Str::npos) e = list.size();
            const Str item = list.substr(s, e - s);
            u32 m = 0;
            if (!specific_right(item, m) && !simple_right(item, m)) return false;
            mask |= m;
            s = e + 1;
        }
        return true;
    }
    return simple_right(text.substr(i), mask);
}

std::string rights_text(u32 mask, bool basic) {
    std::string out;
    const auto add = [&](const char* n) {
        if (!out.empty()) out += ',';
        out += n;
    };
    u32 covered = 0;
    u32 m = mask;
    if (basic) {
        m = map_generic(mask);
        for (const Named& n : kSimple) {
            if ((m & n.bits) == n.bits && (n.bits & ~covered) != 0) {
                add(n.name);
                covered |= n.bits;
            }
        }
    }
    for (const Named& n : kShown)
        if ((m & n.bits) != 0 && (covered & n.bits) == 0) add(n.name);
    return out;
}

namespace {

class Icacls {
public:
    explicit Icacls(IcaclsHost& h) : h_(h), out_(h) {}

    u32 run() {
        const std::vector<Str> argv = h_.arguments();
        if (argv.size() <= 1) {
            out_.out(usage_text());
            return ERROR_BAD_ARGUMENTS;
        }
        if (argv[1] == u"/?") {
            out_.out(usage_text());
            return 0;
        }
        if (!argv[1].empty() && argv[1][0] == u'/') {
            out_.out(usage_text());
            out_.err(u"First parameter must be a file name pattern or \"/?\"\r\n");
            return ERROR_INVALID_PARAMETER;
        }
        if (auto bad = parse(argv)) {
            out_.err(u"Invalid parameter \"" + *bad + u"\"\r\n");
            return ERROR_INVALID_PARAMETER;
        }
        if (!opt_.substitutes.empty() && opt_.mode != Mode::Restore) {
            // Measured: /substitute without /restore processes nothing and
            // prints this, exit -1.
            summary();
            out_.out(u"what?  Flags == 10000000\r\n");
            return 0xFFFFFFFFu;
        }
        if (const u32 code = resolve(); code != 0) return code;
        if (opt_.mode == Mode::Restore) return restore();
        walk_name();
        if (opt_.mode == Mode::FindSid && !found_any_) out_.out(u"No files with a matching SID was found\r\n");
        if (opt_.mode == Mode::Save && !stopped_) {
            Str err;
            if (!h_.write_file(opt_.save_file, save_bytes_, err)) {
                out_.err(err + u"\r\n");
                exit_ = 2;
            }
        }
        summary();
        return opt_.cont && opt_.mode != Mode::Save ? 0 : exit_;
    }

private:
    /// nullopt when the arguments are good, else the offending one.
    std::optional<Str> parse(const std::vector<Str>& argv) {
        opt_.name = argv[1];
        bool any_edit = false;
        const auto set_mode = [&](Mode m) {
            if (opt_.mode != Mode::Show && opt_.mode != m) return false;
            if (m != Mode::Edit && any_edit) return false;
            opt_.mode = m;
            return true;
        };
        usize i = 2;
        while (i < argv.size()) {
            const Str& a = argv[i];
            if (a.empty() || a[0] != u'/') return a;
            ++i;
            const auto take_list = [&](OpKind kind, bool perms) -> std::optional<Str> {
                const Str sw = a;
                usize n = 0;
                while (i < argv.size() && !(argv[i].size() > 0 && argv[i][0] == u'/')) {
                    Op op;
                    op.kind = kind;
                    if (perms) {
                        Str perm;
                        if (!split_grant(argv[i], op.account, perm) || !parse_perm(perm, op.flags, op.mask))
                            return argv[i];
                    } else {
                        op.account = argv[i];
                    }
                    op.arg = op.account;
                    opt_.ops.push_back(op);
                    ++i;
                    ++n;
                }
                if (n == 0) return sw;
                return std::nullopt;
            };
            const auto single = [&](Str& into) -> bool {
                if (i >= argv.size() || (!argv[i].empty() && argv[i][0] == u'/')) return false;
                into = argv[i++];
                return true;
            };
            if (iequals(a, u"/T")) { opt_.recurse = true; continue; }
            if (iequals(a, u"/C")) { opt_.cont = true; continue; }
            if (iequals(a, u"/L")) { opt_.link = true; continue; }
            if (iequals(a, u"/Q")) { opt_.quiet = true; continue; }
            if (iequals(a, u"/grant") || iequals(a, u"/grant:r") || iequals(a, u"/deny")) {
                if (!set_mode(Mode::Edit)) return a;
                any_edit = true;
                const OpKind k = iequals(a, u"/deny") ? OpKind::Deny : iequals(a, u"/grant:r") ? OpKind::GrantReplace : OpKind::Grant;
                if (auto bad = take_list(k, true)) return bad;
                continue;
            }
            if (iequals(a, u"/remove") || iequals(a, u"/remove:g") || iequals(a, u"/remove:d")) {
                if (!set_mode(Mode::Edit)) return a;
                any_edit = true;
                const OpKind k = iequals(a, u"/remove:g") ? OpKind::RemoveGrant : iequals(a, u"/remove:d") ? OpKind::RemoveDeny : OpKind::Remove;
                if (auto bad = take_list(k, false)) return bad;
                continue;
            }
            if (istarts(a, u"/inheritance:")) {
                const Str v = a.substr(13);
                Op op;
                if (iequals(v, u"e")) op.kind = OpKind::InheritE;
                else if (iequals(v, u"d")) op.kind = OpKind::InheritD;
                else if (iequals(v, u"r")) op.kind = OpKind::InheritR;
                else return a;
                if (!set_mode(Mode::Edit)) return a;
                any_edit = true;
                opt_.ops.push_back(op);
                continue;
            }
            if (iequals(a, u"/reset")) {
                if (!set_mode(Mode::Edit)) return a;
                any_edit = true;
                Op op;
                op.kind = OpKind::Reset;
                opt_.ops.push_back(op);
                continue;
            }
            if (iequals(a, u"/setintegritylevel")) {
                if (!set_mode(Mode::Edit)) return a;
                any_edit = true;
                usize n = 0;
                while (i < argv.size() && !(argv[i].size() > 0 && argv[i][0] == u'/')) {
                    Op op;
                    op.kind = OpKind::Label;
                    op.account = argv[i++];
                    op.arg = op.account;
                    opt_.ops.push_back(op);
                    ++n;
                }
                if (n == 0) return a;
                continue;
            }
            if (iequals(a, u"/setowner")) {
                if (!set_mode(Mode::SetOwner) || !single(opt_.owner_arg)) return a;
                continue;
            }
            if (iequals(a, u"/findsid")) {
                if (!set_mode(Mode::FindSid) || !single(opt_.findsid_arg)) return a;
                continue;
            }
            if (iequals(a, u"/verify")) {
                if (!set_mode(Mode::Verify)) return a;
                continue;
            }
            if (iequals(a, u"/save")) {
                if (!set_mode(Mode::Save) || !single(opt_.save_file)) return a;
                continue;
            }
            if (iequals(a, u"/restore")) {
                if (!set_mode(Mode::Restore) || !single(opt_.restore_file)) return a;
                continue;
            }
            if (iequals(a, u"/substitute")) {
                usize n = 0;
                while (i + 1 < argv.size() && !(argv[i].size() > 0 && argv[i][0] == u'/') &&
                       !(argv[i + 1].size() > 0 && argv[i + 1][0] == u'/')) {
                    opt_.substitutes.emplace_back(argv[i], argv[i + 1]);
                    i += 2;
                    ++n;
                }
                if (n == 0) return a;
                continue;
            }
            return a;
        }
        return std::nullopt;
    }

    /// An account argument's SID, or an error code.
    std::optional<Bytes> account_sid(const Str& account, u32& error) {
        if (!account.empty() && account[0] == u'*') {
            auto sid = h_.string_sid(account.substr(1), error);
            if (!sid) return std::nullopt;
            if (!h_.lookup_sid(*sid)) {
                error = ERROR_NONE_MAPPED;
                return std::nullopt;
            }
            return sid;
        }
        return h_.lookup_name(account, error);
    }

    /// Resolve every account before touching an object; 0 or the exit code.
    u32 resolve() {
        for (Op& op : opt_.ops) {
            if (op.kind == OpKind::Label) {
                if (!parse_label(op)) {
                    out_.err(op.arg + u": " + message(ERROR_INVALID_PARAMETER));
                    failed_ = 1;
                    summary();
                    return ERROR_INVALID_PARAMETER;
                }
                continue;
            }
            if (op.kind == OpKind::InheritE || op.kind == OpKind::InheritD || op.kind == OpKind::InheritR ||
                op.kind == OpKind::Reset)
                continue;
            u32 error = 0;
            auto sid = account_sid(op.account, error);
            if (!sid) {
                out_.err(op.arg + u": " + message(error));
                failed_ = 1;
                summary();
                return error;
            }
            op.sid = *sid;
        }
        if (opt_.mode == Mode::SetOwner) {
            u32 error = 0;
            auto sid = account_sid(opt_.owner_arg, error);
            if (!sid) {
                out_.err(message(error));
                summary();
                return error;
            }
            owner_ = *sid;
        }
        if (opt_.mode == Mode::FindSid) {
            u32 error = 0;
            auto sid = account_sid(opt_.findsid_arg, error);
            if (!sid) {
                out_.out(u"No files with a matching SID was found\r\n");
                summary();
                return error;
            }
            findsid_ = *sid;
        }
        for (auto& [from, to] : opt_.substitutes) {
            u32 error = 0;
            auto a = account_sid(from, error);
            if (!a) { out_.err(from + u": " + message(error)); summary(); return error; }
            auto b = account_sid(to, error);
            if (!b) { out_.err(to + u": " + message(error)); summary(); return error; }
            subst_.emplace_back(*a, *b);
        }
        return 0;
    }

    /// /setintegritylevel [(OI)(CI)...]L[ow]|M[edium]|H[igh][:policy]
    /// (policy NW, NR, NX; NW by default).
    bool parse_label(Op& op) {
        Str t = op.account;
        op.flags = 0;
        while (!t.empty() && t[0] == u'(') {
            const usize close = t.find(u')');
            if (close == Str::npos) return false;
            const Str g = t.substr(1, close - 1);
            if (iequals(g, u"OI")) op.flags |= OBJECT_INHERIT;
            else if (iequals(g, u"CI")) op.flags |= CONTAINER_INHERIT;
            else if (iequals(g, u"IO")) op.flags |= INHERIT_ONLY;
            else if (iequals(g, u"NP")) op.flags |= NO_PROPAGATE;
            else return false;
            t = t.substr(close + 1);
        }
        Str policy;
        if (const usize colon = t.find(u':'); colon != Str::npos) {
            policy = t.substr(colon + 1);
            t = t.substr(0, colon);
        }
        u32 rid = 0;
        if (iequals(t, u"L") || iequals(t, u"Low")) rid = 0x1000;
        else if (iequals(t, u"M") || iequals(t, u"Medium")) rid = 0x2000;
        else if (iequals(t, u"H") || iequals(t, u"High")) rid = 0x3000;
        else return false;
        op.mask = 0x1;  // SYSTEM_MANDATORY_LABEL_NO_WRITE_UP
        if (!policy.empty()) {
            op.mask = 0;
            for (usize s = 0; s < policy.size(); s += 2) {
                const Str p = policy.substr(s, 2);
                if (iequals(p, u"NW")) op.mask |= 0x1;
                else if (iequals(p, u"NR")) op.mask |= 0x2;
                else if (iequals(p, u"NX")) op.mask |= 0x4;
                else return false;
            }
        }
        // S-1-16-<rid>: Mandatory Label authority.
        op.sid = {1, 1, 0, 0, 0, 0, 0, 16, 0, 0, 0, 0};
        put32(op.sid, 8, rid);
        return true;
    }

    Str message(u32 code) {
        Str m = h_.system_message(code);
        if (m.empty()) m = u"Error " + number(code) + u"\r\n";
        return m;
    }

    void summary() {
        out_.out(u"Successfully processed " + number(ok_) + u" files; Failed processing " + number(failed_) +
                 u" files\r\n");
    }

    // ---- Walking the name ------------------------------------------------------------

    static bool has_wildcard(const Str& leaf) { return leaf.find_first_of(u"*?") != Str::npos; }
    static usize last_sep(const Str& s) {
        const usize p = s.find_last_of(u"\\/");
        return p;
    }
    static Str join(const Str& dir, const Str& leaf) {
        if (dir.empty()) return leaf;
        const char16_t last = dir.back();
        return last == u'\\' || last == u'/' ? dir + leaf : dir + u"\\" + leaf;
    }

    void walk_name() {
        const Str& name = opt_.name;
        const usize sep = last_sep(name);
        const Str dir = sep == Str::npos ? Str{} : name.substr(0, sep + 1);
        const Str leaf = sep == Str::npos ? name : name.substr(sep + 1);
        base_len_ = dir.size();
        if (!has_wildcard(leaf)) {
            if (!visit(name)) return;
            if (opt_.recurse) {
                u32 error = 0;
                const u32 attrs = h_.attributes(name, error);
                if (attrs != INVALID_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0)
                    walk(name, u"*");
            }
            return;
        }
        u32 error = 0;
        auto matches = h_.find(name, error);
        if (!matches) {
            fail(name, error);
            return;
        }
        for (const Entry& e : *matches)
            if (!visit(dir + e.name)) return;
        if (opt_.recurse) recurse_subdirs(dir, leaf);
    }

    /// Every entry of @p dir matching @p pattern, then each subdirectory.
    bool walk(const Str& dir, const Str& pattern) {
        u32 error = 0;
        if (auto matches = h_.find(join(dir, pattern), error)) {
            for (const Entry& e : *matches)
                if (!visit(join(dir, e.name))) return false;
        }
        return recurse_subdirs(dir, pattern);
    }

    bool recurse_subdirs(const Str& dir, const Str& pattern) {
        u32 error = 0;
        auto all = h_.find(join(dir, u"*"), error);
        if (!all) return true;
        for (const Entry& e : *all) {
            if (!e.directory) continue;
            if (!walk(join(dir, e.name), pattern)) return false;
        }
        return true;
    }

    /// Report a failed object; false when the run stops here.
    bool fail(const Str& name, u32 error) {
        out_.err(name + u": " + message(error));
        ++failed_;
        exit_ = error;
        if (!opt_.cont) stopped_ = true;
        return opt_.cont;
    }

    /// Process one object; false when the run stops.
    bool visit(const Str& name) {
        if (stopped_) return false;
        const bool write = opt_.mode == Mode::Edit || opt_.mode == Mode::SetOwner || opt_.mode == Mode::Restore;
        u32 error = 0;
        const u64 h = h_.open(name, write, opt_.link, error);
        if (h == 0) return fail(name, error);
        error = 0;
        switch (opt_.mode) {
            case Mode::Show: error = show(h, name); break;
            case Mode::Edit: error = edit(h); break;
            case Mode::SetOwner: error = h_.set_security(h, kOwnerInfo, &owner_, nullptr, nullptr); break;
            case Mode::FindSid: error = findsid(h, name); break;
            case Mode::Verify: error = verify(h, name); break;
            case Mode::Save: error = save(h, name); break;
            case Mode::Restore: break;
        }
        h_.close(h);
        if (error == kNotCounted) return true;
        if (error != 0) return fail(name, error);
        ++ok_;
        if ((opt_.mode == Mode::Edit || opt_.mode == Mode::SetOwner || opt_.mode == Mode::Verify ||
             opt_.mode == Mode::Save) &&
            !opt_.quiet)
            out_.out(u"processed file: " + name + u"\r\n");
        return true;
    }

    static constexpr u32 kNotCounted = 0xFFFFFFFFu;

    std::optional<Descriptor> read(u64 h, u32 info, u32& error) {
        auto sd = h_.get_security(h, info, error);
        if (!sd) return std::nullopt;
        return parse_sd(*sd);
    }

    // ---- Listing ------------------------------------------------------------------------

    Str account_text(const Bytes& sid) {
        if (auto n = h_.lookup_sid(sid)) return *n;
        return h_.sid_string(sid);
    }

    static Str flags_text(u8 f) {
        Str t;
        if (f & INHERITED) t += u"(I)";
        if (f & OBJECT_INHERIT) t += u"(OI)";
        if (f & CONTAINER_INHERIT) t += u"(CI)";
        if (f & INHERIT_ONLY) t += u"(IO)";
        if (f & NO_PROPAGATE) t += u"(NP)";
        return t;
    }

    Str ace_text(const Ace& a) {
        Str t = account_text(a.sid) + u":" + flags_text(a.flags);
        if (a.type == SYSTEM_MANDATORY_LABEL) {
            std::string r;
            const auto add = [&](const char* n) { if (!r.empty()) r += ','; r += n; };
            if (a.mask & 0x1) add("NW");
            if (a.mask & 0x2) add("NR");
            if (a.mask & 0x4) add("NX");
            if (!r.empty()) t += u"(" + widen(r) + u")";
            return t;
        }
        if (a.type == ACCESS_DENIED) t += u"(DENY)";
        const std::string r = rights_text(a.mask, a.basic());
        if (!r.empty()) t += u"(" + widen(r) + u")";
        return t;
    }

    u32 show(u64 h, const Str& name) {
        u32 error = 0;
        auto d = read(h, kDaclInfo | kLabelInfo, error);
        if (!d) {
            error = 0;
            d = read(h, kDaclInfo, error);
            if (!d) return error;
        }
        const Str indent(name.size() + 1, u' ');
        if (!d->dacl.present) {
            out_.out(name + u"  No permissions are set. All users have full control.\n");
            return 0;
        }
        std::vector<Str> lines;
        for (const Ace& a : d->dacl.aces) lines.push_back(ace_text(a));
        if (d->sacl.present)
            for (const Ace& a : d->sacl.aces)
                if (a.type == SYSTEM_MANDATORY_LABEL) lines.push_back(ace_text(a));
        if (lines.empty()) {
            out_.out(name + u" \n");
            return 0;
        }
        Str t;
        for (usize i = 0; i < lines.size(); ++i) t += (i == 0 ? name + u" " : indent) + lines[i] + u"\n";
        t += u"\n";
        out_.out(t);
        return 0;
    }

    // ---- Edits ----------------------------------------------------------------------------

    static void strip(std::vector<Ace>& aces, u8 type, const Bytes& sid, u8 flags, u32 mask) {
        for (usize i = 0; i < aces.size();) {
            Ace& a = aces[i];
            if (a.type == type && a.flags == flags && a.sid == sid) {
                const u32 kept = (a.mask & ~mask) | (a.mask & SYNCHRONIZE);
                if ((kept & ~SYNCHRONIZE) == 0) {
                    aces.erase(aces.begin() + static_cast<std::ptrdiff_t>(i));
                    continue;
                }
                a.mask = kept;
            }
            ++i;
        }
    }

    static void insert_allow(std::vector<Ace>& aces, Ace ace) {
        auto at = std::find_if(aces.begin(), aces.end(), [](const Ace& a) { return a.type == ACCESS_ALLOWED; });
        aces.insert(at, std::move(ace));
    }

    u32 edit(u64 h) {
        bool dacl_ops = false;
        std::vector<const Op*> labels;
        for (const Op& op : opt_.ops) {
            if (op.kind == OpKind::Label) labels.push_back(&op);
            else dacl_ops = true;
        }
        if (dacl_ops) {
            u32 error = 0;
            auto d = read(h, kDaclInfo, error);
            if (!d) return error;
            std::vector<Ace> explicit_aces, inherited_aces;
            for (const Ace& a : d->dacl.aces) (a.inherited() ? inherited_aces : explicit_aces).push_back(a);
            bool is_protected = (d->control & SE_DACL_PROTECTED) != 0;
            for (const Op& op : opt_.ops) {
                switch (op.kind) {
                    case OpKind::Grant: {
                        strip(explicit_aces, ACCESS_DENIED, op.sid, op.flags, op.mask);
                        auto it = std::find_if(explicit_aces.begin(), explicit_aces.end(), [&](const Ace& a) {
                            return a.type == ACCESS_ALLOWED && a.flags == op.flags && a.sid == op.sid;
                        });
                        if (it != explicit_aces.end()) { it->mask |= op.mask; break; }
                        insert_allow(explicit_aces, Ace{ACCESS_ALLOWED, op.flags, op.mask, op.sid, {}});
                        break;
                    }
                    case OpKind::GrantReplace:
                        std::erase_if(explicit_aces, [&](const Ace& a) {
                            return a.type == ACCESS_ALLOWED && a.flags == op.flags && a.sid == op.sid;
                        });
                        insert_allow(explicit_aces, Ace{ACCESS_ALLOWED, op.flags, op.mask, op.sid, {}});
                        break;
                    case OpKind::Deny:
                        strip(explicit_aces, ACCESS_ALLOWED, op.sid, op.flags, op.mask);
                        explicit_aces.insert(explicit_aces.begin(), Ace{ACCESS_DENIED, op.flags, op.mask, op.sid, {}});
                        break;
                    case OpKind::Remove:
                    case OpKind::RemoveGrant:
                    case OpKind::RemoveDeny:
                        std::erase_if(explicit_aces, [&](const Ace& a) {
                            if (!a.basic() || a.sid != op.sid) return false;
                            if (op.kind == OpKind::RemoveGrant) return a.type == ACCESS_ALLOWED;
                            if (op.kind == OpKind::RemoveDeny) return a.type == ACCESS_DENIED;
                            return true;
                        });
                        break;
                    case OpKind::InheritE: is_protected = false; break;
                    case OpKind::InheritD:
                        for (Ace a : inherited_aces) {
                            a.flags = static_cast<u8>(a.flags & ~INHERITED);
                            explicit_aces.push_back(std::move(a));
                        }
                        inherited_aces.clear();
                        is_protected = true;
                        break;
                    case OpKind::InheritR:
                        inherited_aces.clear();
                        is_protected = true;
                        break;
                    case OpKind::Reset:
                        explicit_aces.clear();
                        is_protected = false;
                        break;
                    case OpKind::Label: break;
                }
            }
            const Bytes acl = build_acl(explicit_aces, d->dacl.revision);
            const u32 info = kDaclInfo | (is_protected ? kProtectedDacl : kUnprotectedDacl);
            if (const u32 e = h_.set_security(h, info, nullptr, &acl, nullptr); e != 0) return e;
        }
        if (!labels.empty()) {
            std::vector<Ace> sacl;
            for (const Op* op : labels) sacl.push_back(Ace{SYSTEM_MANDATORY_LABEL, op->flags, op->mask, op->sid, {}});
            const Bytes acl = build_acl(sacl, 2);
            if (const u32 e = h_.set_security(h, kLabelInfo, nullptr, nullptr, &acl); e != 0) return e;
        }
        return 0;
    }

    // ---- findsid / verify / save / restore ------------------------------------------------

    u32 findsid(u64 h, const Str& name) {
        u32 error = 0;
        auto d = read(h, kDaclInfo, error);
        if (!d) return error;
        for (const Ace& a : d->dacl.aces) {
            if (a.sid == findsid_) {
                out_.out(u"SID Found: " + name + u".\r\n");
                found_any_ = true;
                break;
            }
        }
        return 0;
    }

    u32 verify(u64 h, const Str& name) {
        u32 error = 0;
        auto d = read(h, kDaclInfo, error);
        if (!d) return error;
        // Canonical: explicit denies, explicit grants, then inherited ACEs.
        int last = 0;
        for (const Ace& a : d->dacl.aces) {
            const int rank = a.inherited() ? 2 : a.type == ACCESS_DENIED ? 0 : 1;
            if (rank < last) {
                out_.out(name + u": Ace entries not in canonical order.\r\n");
                return kNotCounted;
            }
            last = rank;
        }
        return 0;
    }

    u32 save(u64 h, const Str& name) {
        u32 error = 0;
        auto sd = h_.get_security(h, kDaclInfo, error);
        if (!sd) return error;
        const Str rel = name.size() >= base_len_ ? name.substr(base_len_) : name;
        const Str text = rel + u"\r\n" + h_.sd_string(*sd, kDaclInfo) + u"\r\n";
        for (char16_t c : text) {
            save_bytes_.push_back(static_cast<u8>(c));
            save_bytes_.push_back(static_cast<u8>(c >> 8));
        }
        return 0;
    }

    u32 restore() {
        Str crt_error;
        auto bytes = h_.read_file(opt_.restore_file, crt_error);
        if (!bytes) {
            out_.err(crt_error + u"\r\n");
            summary();
            return 2;
        }
        Str text;
        for (usize i = 0; i + 1 < bytes->size(); i += 2)
            text.push_back(static_cast<char16_t>((*bytes)[i] | ((*bytes)[i + 1] << 8)));
        std::vector<Str> lines;
        usize s = 0;
        while (s < text.size()) {
            usize e = text.find(u'\n', s);
            if (e == Str::npos) e = text.size();
            Str line = text.substr(s, e - s);
            if (!line.empty() && line.back() == u'\r') line.pop_back();
            lines.push_back(line);
            s = e + 1;
        }
        for (usize i = 0; i + 1 < lines.size(); i += 2) {
            if (lines[i].empty()) continue;
            const Str path = join(opt_.name, lines[i]);
            u32 error = 0;
            auto sd = h_.string_sd(lines[i + 1], error);
            if (!sd) {
                if (!fail(path, error)) break;
                continue;
            }
            Descriptor d = parse_sd(*sd);
            std::vector<Ace> aces;
            for (Ace a : d.dacl.aces) {
                for (const auto& [from, to] : subst_) {
                    if (a.sid == from) {
                        // Measured: a substituted ACE is rebuilt without its
                        // inheritance flags.
                        a.sid = to;
                        a.flags = 0;
                        a.raw.clear();
                        break;
                    }
                }
                if (!a.inherited()) aces.push_back(std::move(a));
            }
            const u64 h = h_.open(path, true, opt_.link, error);
            if (h == 0) {
                if (!fail(path, error)) break;
                continue;
            }
            const Bytes acl = build_acl(aces, d.dacl.revision);
            const u32 info = kDaclInfo | ((d.control & SE_DACL_PROTECTED) ? kProtectedDacl : kUnprotectedDacl);
            error = h_.set_security(h, info, nullptr, d.dacl.present ? &acl : nullptr, nullptr);
            h_.close(h);
            if (error != 0) {
                if (!fail(path, error)) break;
                continue;
            }
            ++ok_;
            if (!opt_.quiet) out_.out(u"processed file: " + path + u"\r\n");
        }
        summary();
        return opt_.cont ? 0 : exit_;
    }

    IcaclsHost& h_;
    Out out_;
    Options opt_;
    Bytes owner_, findsid_;
    std::vector<std::pair<Bytes, Bytes>> subst_;
    Bytes save_bytes_;
    usize base_len_ = 0;
    u64 ok_ = 0, failed_ = 0;
    u32 exit_ = 0;
    bool stopped_ = false, found_any_ = false;
};

}  // namespace

u32 run_icacls(IcaclsHost& host) {
    Icacls program(host);
    return program.run();
}

}  // namespace vitreo::winapi::sysprog::icacls
