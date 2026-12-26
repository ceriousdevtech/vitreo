// SPDX-License-Identifier: LGPL-2.1-only
//
// cmd.exe file built-ins: DEL / ERASE, REN / RENAME, MOVE, COPY, TYPE, DIR,
// MKLINK. Learn "Windows Commands" for each; texts, ordering and
// ERRORLEVEL effects measured by tools/oracle_probe/cmd (filecmds, dir_cmd,
// dir_format, mklink_cmd, el_success, el_fail).

#include "winapi/system/sysprog/cmd/cmd_interp.hpp"

#include <algorithm>

namespace vitreo::winapi::sysprog::cmd {

namespace {

constexpr u32 GENERIC_READ = 0x80000000u;
constexpr u32 GENERIC_WRITE = 0x40000000u;
constexpr u32 FILE_SHARE_READ = 1, FILE_SHARE_WRITE = 2;
constexpr u32 CREATE_ALWAYS = 2, OPEN_EXISTING = 3, OPEN_ALWAYS = 4;
constexpr u32 FA_READONLY = 0x1, FA_HIDDEN = 0x2, FA_SYSTEM = 0x4, FA_DIRECTORY = 0x10, FA_ARCHIVE = 0x20;
constexpr u32 FA_REPARSE = 0x400, FA_NOT_INDEXED = 0x2000, FA_OFFLINE = 0x1000;
constexpr u32 kInvalidAttributes = 0xFFFFFFFFu;

[[nodiscard]] bool is_dir(u32 a) { return a != kInvalidAttributes && (a & FA_DIRECTORY) != 0; }

/// The matches of @p pattern without "." and "..".
std::vector<FindData> matches(CmdHost& h, const Str& pattern) {
    std::vector<FindData> out;
    if (auto found = h.find_files(pattern)) {
        for (FindData& f : *found)
            if (f.name != u"." && f.name != u"..") out.push_back(std::move(f));
    }
    return out;
}

/// The /A attribute filter: required set and forbidden set.
struct AttrFilter {
    u32 must = 0;
    u32 must_not = 0;
    bool all = false;
    bool given = false;
};

bool parse_attr_filter(const Str& spec, AttrFilter& f) {
    f.given = true;
    if (spec.empty()) {
        f.all = true;
        return true;
    }
    bool neg = false;
    for (const char16_t c : spec) {
        if (c == u'-') {
            neg = true;
            continue;
        }
        u32 bit = 0;
        switch (upper(c)) {
            case u'D': bit = FA_DIRECTORY; break;
            case u'H': bit = FA_HIDDEN; break;
            case u'S': bit = FA_SYSTEM; break;
            case u'L': bit = FA_REPARSE; break;
            case u'R': bit = FA_READONLY; break;
            case u'A': bit = FA_ARCHIVE; break;
            case u'I': bit = FA_NOT_INDEXED; break;
            case u'O': bit = FA_OFFLINE; break;
            default: return false;
        }
        (neg ? f.must_not : f.must) |= bit;
        neg = false;
    }
    return true;
}

bool passes(const AttrFilter& f, u32 a, u32 default_exclude) {
    if (!f.given) return (a & default_exclude) == 0;
    if (f.all) return true;
    if ((a & f.must) != f.must) return false;
    if ((a & f.must_not) != 0) return false;
    // Hidden / system stay excluded unless the filter names them.
    const u32 named = f.must | f.must_not;
    if ((named & FA_HIDDEN) == 0 && (a & FA_HIDDEN) != 0) return false;
    if ((named & FA_SYSTEM) == 0 && (a & FA_SYSTEM) != 0) return false;
    return true;
}

/// REN's wildcard mask applied to @p name (name and extension parts).
Str rename_mask(const Str& name, const Str& mask) {
    const auto apply = [](const Str& src, const Str& m) {
        Str out;
        usize si = 0;
        for (usize mi = 0; mi < m.size(); ++mi) {
            const char16_t c = m[mi];
            if (c == u'*') {
                out += si < src.size() ? src.substr(si) : Str{};
                si = src.size();
            } else if (c == u'?') {
                if (si < src.size()) out.push_back(src[si]);
                ++si;
            } else {
                out.push_back(c);
                ++si;
            }
        }
        return out;
    };
    if (!has_wildcards(mask)) return mask;
    const usize nd = name.find_last_of(u'.');
    const usize md = mask.find_last_of(u'.');
    const Str nbase = nd == Str::npos ? name : name.substr(0, nd);
    const Str next = nd == Str::npos ? Str{} : name.substr(nd + 1);
    if (md == Str::npos) return apply(name, mask);
    Str out = apply(nbase, mask.substr(0, md));
    const Str ext = apply(next, mask.substr(md + 1));
    if (!ext.empty()) out += u"." + ext;
    return out;
}

Str count_line(usize n, const char* what) { return pad_left(to_str(static_cast<i64>(n)), 9) + u" " + S(what) + S("\r\n"); }

}  // namespace

// ---- DEL ------------------------------------------------------------------------

i32 Interpreter::bi_del(const Str& args, const Str&) {
    bool prompt = false, force = false, recurse = false, quiet = false;
    AttrFilter filter;
    std::vector<Str> targets;
    for (const Str& w : words(args)) {
        if (w.size() >= 2 && w[0] == u'/') {
            const Str sw = to_upper(w.substr(1));
            if (sw == u"P") prompt = true;
            else if (sw == u"F") force = true;
            else if (sw == u"S") recurse = true;
            else if (sw == u"Q") quiet = true;
            else if (sw[0] == u'A') {
                Str spec = sw.substr(1);
                if (!spec.empty() && spec[0] == u':') spec = spec.substr(1);
                if (!parse_attr_filter(spec, filter)) {
                    err(S("Invalid switch - ") + w + S("\r\n"));
                    errorlevel = 1;
                    return 1;
                }
            } else {
                err(S("Invalid switch - ") + w + S("\r\n"));
                errorlevel = 1;
                return 1;
            }
            continue;
        }
        targets.push_back(w);
    }
    if (targets.empty()) {
        syntax_incorrect();
        errorlevel = 1;
        return 1;
    }
    for (const Str& t : targets) {
        const Str f = full(strip_quotes(t));
        const bool dir_target = is_dir(h.file_attributes(f));
        const Str pattern = dir_target ? join_path(f, S("*")) : f;
        const Str dir = dir_part(pattern);
        const Str leaf = leaf_part(pattern);
        const bool all = leaf == u"*" || leaf == u"*.*";
        if (all && !quiet) {
            out(join_path(dir, S("*")) + S(", Are you sure (Y/N)? "));
            const auto answer = read_stdin_line();
            if (!answer || answer->empty() || upper((*answer)[0]) != u'Y') continue;
        }
        bool any = false;
        const std::function<void(const Str&)> walk = [&](const Str& d) {
            for (const FindData& m : matches(h, join_path(d, leaf))) {
                if ((m.attributes & FA_DIRECTORY) != 0) continue;
                if (!passes(filter, m.attributes, FA_HIDDEN | FA_SYSTEM)) continue;
                any = true;
                const Str p = join_path(d, m.name);
                if (prompt) {
                    out(p + S(", Delete (Y/N)? "));
                    const auto answer = read_stdin_line();
                    if (!answer || answer->empty() || upper((*answer)[0]) != u'Y') continue;
                }
                if ((m.attributes & FA_READONLY) != 0) {
                    if (!force) {
                        err(p + S("\r\nAccess is denied.\r\n"));
                        continue;
                    }
                    (void)h.set_file_attributes(p, m.attributes & ~FA_READONLY);
                }
                if (!h.delete_file(p)) {
                    err(p + S("\r\n") + system_text(h.last_error()) + S("\r\n"));
                    continue;
                }
                if (recurse) out(S("Deleted file - ") + p + S("\r\n"));
            }
            if (!recurse) return;
            for (const FindData& sub : matches(h, join_path(d, S("*"))))
                if ((sub.attributes & FA_DIRECTORY) != 0 && (sub.attributes & FA_REPARSE) == 0)
                    walk(join_path(d, sub.name));
        };
        const Str base = dir.size() > 3 && dir.back() == u'\\' ? dir.substr(0, dir.size() - 1) : dir;
        walk(base);
        if (!any && !dir_target) err(S("Could Not Find ") + pattern + S("\r\n"));
    }
    errorlevel = 0;
    return 0;
}

// ---- REN ------------------------------------------------------------------------

i32 Interpreter::bi_ren(const Str& args, const Str&) {
    const std::vector<Str> w = words(args);
    if (w.size() != 2) {
        syntax_incorrect();
        errorlevel = 1;
        return 1;
    }
    const Str src = strip_quotes(w[0]);
    const Str dst = strip_quotes(w[1]);
    if (dst.find_first_of(u"\\/:") != Str::npos) {
        syntax_incorrect();
        errorlevel = 1;
        return 1;
    }
    const Str f = full(src);
    const Str dir = dir_part(f);
    const std::vector<FindData> found = matches(h, f);
    if (found.empty()) {
        err(S("The system cannot find the file specified.\r\n"));
        errorlevel = 1;
        return 1;
    }
    bool failed = false;
    for (const FindData& m : found) {
        const Str target = rename_mask(m.name, dst);
        if (!h.move_file(dir + m.name, dir + target, 0)) {
            const u32 e = h.last_error();
            if (e == 183 || e == 80 || e == 2) err(S("A duplicate file name exists, or the file\r\ncannot be found.\r\n"));
            else err_system(e);
            failed = true;
        }
    }
    errorlevel = failed ? 1 : 0;
    return failed ? 1 : 0;
}

// ---- MOVE -----------------------------------------------------------------------

i32 Interpreter::bi_move(const Str& args, const Str&) {
    constexpr u32 MOVEFILE_REPLACE_EXISTING = 1, MOVEFILE_COPY_ALLOWED = 2;
    bool overwrite = !frames.empty();
    if (auto c = h.get_env(u"COPYCMD")) {
        if (iequals(trim_blanks(*c), S("/y"))) overwrite = true;
        if (iequals(trim_blanks(*c), S("/-y"))) overwrite = false;
    }
    std::vector<Str> items;
    for (const Str& w : words(args)) {
        if (iequals(w, S("/y"))) overwrite = true;
        else if (iequals(w, S("/-y"))) overwrite = false;
        else if (w.size() >= 2 && w[0] == u'/') {
            err(S("Invalid switch - ") + w + S("\r\n"));
            errorlevel = 1;
            return 1;
        } else items.push_back(strip_quotes(w));
    }
    if (items.empty()) {
        syntax_incorrect();
        errorlevel = 1;
        return 1;
    }
    const Str dest = items.size() >= 2 ? items.back() : Str(S("."));
    if (items.size() > 2) {
        syntax_incorrect();
        errorlevel = 1;
        return 1;
    }
    const Str src = full(items[0]);
    const Str dst_full = full(dest);
    std::vector<FindData> found = matches(h, src);
    if (found.empty()) {
        err(S("The system cannot find the file specified.\r\n"));
        errorlevel = 1;
        return 1;
    }
    const bool wild = has_wildcards(items[0]);
    const Str sdir = dir_part(src);
    usize files = 0, dirs = 0;
    bool failed = false;
    for (const FindData& m : found) {
        const Str from = sdir + m.name;
        Str to = dst_full;
        if (is_dir(h.file_attributes(dst_full))) to = join_path(dst_full, m.name);
        const bool is_directory = (m.attributes & FA_DIRECTORY) != 0;
        if (!is_directory && h.file_attributes(to) != kInvalidAttributes && !iequals(from, to) && !overwrite) {
            out(S("Overwrite ") + to + S("? (Yes/No/All): "));
            const auto answer = read_stdin_line();
            if (!answer || answer->empty()) continue;
            const char16_t a = upper((*answer)[0]);
            if (a == u'A') overwrite = true;
            else if (a != u'Y') continue;
        }
        if (wild) out(from + S("\r\n"));
        if (!h.move_file(from, to, is_directory ? 0 : (MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED))) {
            err_system(h.last_error());
            failed = true;
            continue;
        }
        (is_directory ? dirs : files)++;
    }
    if (failed && files == 0 && dirs == 0) {
        errorlevel = 1;
        return 1;
    }
    if (dirs != 0 && files == 0) out(count_line(dirs, "dir(s) moved."));
    else out(count_line(files, "file(s) moved."));
    errorlevel = failed ? 1 : 0;
    return failed ? 1 : 0;
}

// ---- COPY -----------------------------------------------------------------------

i32 Interpreter::bi_copy(const Str& args, const Str&) {
    bool overwrite = !frames.empty();
    if (auto c = h.get_env(u"COPYCMD")) {
        if (iequals(trim_blanks(*c), S("/y"))) overwrite = true;
        if (iequals(trim_blanks(*c), S("/-y"))) overwrite = false;
    }
    struct Item {
        Str name;
        bool joined = false;   ///< '+' before it
        bool ascii = false;
        bool mode_set = false;
    };
    std::vector<Item> items;
    bool ascii = false, mode_given = false, pending_plus = false;
    // '+' separates concatenated sources even without delimiters.
    Str text;
    for (const char16_t c : args) {
        if (c == u'+') text += S(" + ");
        else text.push_back(c);
    }
    for (const Str& w : words(text)) {
        if (w == u"+") {
            pending_plus = true;
            continue;
        }
        if (w.size() >= 2 && w[0] == u'/') {
            const Str sw = to_upper(w.substr(1));
            if (sw == u"A" || sw == u"B") {
                ascii = sw == u"A";
                mode_given = true;
                if (!items.empty()) {
                    items.back().ascii = ascii;
                    items.back().mode_set = true;
                }
            } else if (sw == u"Y") overwrite = true;
            else if (sw == u"-Y") overwrite = false;
            else if (sw == u"V" || sw == u"Z" || sw == u"D" || sw == u"L") {}
            else if (sw == u"N") unimplemented("COPY /N (short destination names)");
            else {
                out(S("Invalid switch - ") + w + S("\r\n"));
                errorlevel = 1;
                return 1;
            }
            continue;
        }
        Item it;
        it.name = strip_quotes(w);
        it.joined = pending_plus;
        it.ascii = ascii;
        pending_plus = false;
        items.push_back(it);
    }
    if (items.empty()) {
        out(S("The syntax of the command is incorrect.\r\n"));
        errorlevel = 1;
        return 1;
    }
    // The destination: a last item not joined with '+'.
    std::vector<Item> sources;
    Item destination;
    bool have_dest = false;
    for (usize i = 0; i < items.size(); ++i) {
        if (i + 1 == items.size() && i > 0 && !items[i].joined) {
            destination = items[i];
            have_dest = true;
        } else {
            sources.push_back(items[i]);
        }
    }
    bool concatenate = false;
    for (const Item& s : sources)
        if (s.joined) concatenate = true;
    const Str dest_full = have_dest ? full(destination.name) : full(S("."));
    const bool dest_is_dir = is_dir(h.file_attributes(dest_full)) ||
                             (have_dest && !destination.name.empty() && destination.name.back() == u'\\');
    if (!concatenate && sources.size() == 1 && has_wildcards(sources[0].name) && have_dest && !dest_is_dir)
        concatenate = true;

    const auto read_all = [&](const Str& path, std::vector<u8>& data) -> bool {
        const Handle f = h.create_file(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, 0, false);
        if (f == kInvalidHandle || f == 0) return false;
        std::vector<u8> chunk;
        for (;;) {
            u32 got = 0;
            if (!h.read_file(f, chunk, 65536, got) || got == 0) break;
            data.insert(data.end(), chunk.begin(), chunk.begin() + got);
        }
        h.close_handle(f);
        return true;
    };
    const auto write_all = [&](const Str& path, const std::vector<u8>& data, bool append) -> bool {
        const Handle f = h.create_file(path, GENERIC_WRITE, FILE_SHARE_READ, append ? OPEN_ALWAYS : CREATE_ALWAYS, 0x80, false);
        if (f == kInvalidHandle || f == 0) return false;
        if (append) (void)h.seek_end(f);
        const bool ok = data.empty() || h.write_file(f, data.data(), data.size());
        h.close_handle(f);
        return ok;
    };
    const auto confirm = [&](const Str& target) -> bool {
        if (overwrite || h.file_attributes(target) == kInvalidAttributes) return true;
        out(S("Overwrite ") + target + S("? (Yes/No/All): "));
        const auto answer = read_stdin_line();
        if (!answer || answer->empty()) return false;
        const char16_t a = upper((*answer)[0]);
        if (a == u'A') overwrite = true;
        return a == u'Y' || a == u'A';
    };

    if (concatenate) {
        // Sources default to /A when combining (Learn copy).
        Str target = dest_full;
        if (!have_dest) target = full(sources[0].name);
        else if (dest_is_dir) target = join_path(dest_full, leaf_part(sources[0].name));
        std::vector<u8> data;
        bool first = true, any = false;
        for (const Item& s : sources) {
            const Str sf = full(s.name);
            const Str sdir = dir_part(sf);
            for (const FindData& m : matches(h, sf)) {
                if ((m.attributes & FA_DIRECTORY) != 0) continue;
                const Str p = sdir + m.name;
                out((has_wildcards(s.name) ? m.name : s.name) + S("\r\n"));
                std::vector<u8> part;
                if (iequals(p, target) && !first) continue;
                if (!read_all(p, part)) {
                    out(system_text(h.last_error()) + S("\r\n"));
                    continue;
                }
                const bool text_mode = s.mode_set ? s.ascii : !mode_given || ascii;
                if (text_mode) {
                    const auto z = std::find(part.begin(), part.end(), static_cast<u8>(0x1A));
                    part.erase(z, part.end());
                }
                data.insert(data.end(), part.begin(), part.end());
                first = false;
                any = true;
            }
        }
        if (!any) {
            out(S("The system cannot find the file specified.\r\n"));
            out(count_line(0, "file(s) copied."));
            errorlevel = 1;
            return 1;
        }
        const bool dest_text = have_dest && destination.mode_set ? destination.ascii : !mode_given || ascii;
        if (dest_text) data.push_back(0x1A);
        if (!confirm(target)) {
            out(count_line(0, "file(s) copied."));
            return 0;
        }
        if (!write_all(target, data, false)) {
            out(system_text(h.last_error()) + S("\r\n"));
            out(count_line(0, "file(s) copied."));
            errorlevel = 1;
            return 1;
        }
        out(count_line(1, "file(s) copied."));
        errorlevel = 0;
        return 0;
    }

    usize copied = 0;
    bool failed = false;
    for (const Item& s : sources) {
        Str sf = full(s.name);
        const bool source_dir = is_dir(h.file_attributes(sf));
        const bool wild = has_wildcards(s.name) || source_dir;
        if (source_dir) sf = join_path(sf, S("*"));
        const Str sdir = dir_part(sf);
        std::vector<FindData> found = matches(h, sf);
        if (found.empty() && iequals(leaf_part(s.name), S("nul"))) {
            FindData nul;
            nul.name = S("nul");
            found.push_back(nul);
        }
        if (found.empty()) {
            out(S("The system cannot find the file specified.\r\n"));
            errorlevel = 1;
            return 1;
        }
        for (const FindData& m : found) {
            if ((m.attributes & FA_DIRECTORY) != 0) continue;
            const Str from = sdir + m.name;
            const Str to = dest_is_dir ? join_path(dest_full, m.name) : dest_full;
            if (wild) out(m.name + S("\r\n"));
            if (iequals(full(from), full(to))) {
                out(S("The file cannot be copied onto itself.\r\n"));
                failed = true;
                continue;
            }
            if (!confirm(to)) continue;
            if (iequals(leaf_part(from), S("nul"))) {
                // The NUL device copies as an empty file.
                if (!write_all(to, {}, false)) {
                    out(system_text(h.last_error()) + S("\r\n"));
                    failed = true;
                    continue;
                }
                ++copied;
                continue;
            }
            if (!h.copy_file(from, to)) {
                out(system_text(h.last_error()) + S("\r\n"));
                failed = true;
                continue;
            }
            ++copied;
        }
    }
    out(count_line(copied, "file(s) copied."));
    errorlevel = failed ? 1 : 0;
    return failed ? 1 : 0;
}

// ---- TYPE -----------------------------------------------------------------------

i32 Interpreter::bi_type(const Str& args, const Str&) {
    const std::vector<Str> targets = words(args);
    if (targets.empty()) {
        syntax_incorrect();
        errorlevel = 1;
        return 1;
    }
    struct Entry {
        Str path;
        Str shown;
    };
    std::vector<Entry> files;
    bool failed = false;
    for (const Str& t : targets) {
        const Str p = strip_quotes(t);
        if (!has_wildcards(p)) {
            files.push_back({p, p});
            continue;
        }
        const Str f = full(p);
        const std::vector<FindData> found = matches(h, f);
        if (found.empty()) {
            err(S("The system cannot find the file specified.\r\n"));
            failed = true;
        }
        for (const FindData& m : found)
            if ((m.attributes & FA_DIRECTORY) == 0) files.push_back({dir_part(f) + m.name, m.name});
    }
    const bool headers = files.size() > 1 || (targets.size() == 1 && has_wildcards(targets[0]));
    for (const Entry& e : files) {
        const u32 a = h.file_attributes(e.path);
        if (is_dir(a)) {
            err(S("Access is denied.\r\n"));
            failed = true;
            continue;
        }
        const Handle f = h.create_file(e.path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, 0, false);
        if (f == kInvalidHandle || f == 0) {
            err_system(h.last_error());
            failed = true;
            continue;
        }
        if (headers) err(S("\r\n") + e.shown + S("\r\n\r\n\r\n"));
        std::vector<u8> data, chunk;
        for (;;) {
            u32 got = 0;
            if (!h.read_file(f, chunk, 65536, got) || got == 0) break;
            data.insert(data.end(), chunk.begin(), chunk.begin() + got);
        }
        h.close_handle(f);
        if (data.size() >= 2 && data[0] == 0xFF && data[1] == 0xFE) {
            Str text;
            for (usize i = 2; i + 1 < data.size(); i += 2)
                text.push_back(static_cast<char16_t>(data[i] | (data[i + 1] << 8)));
            out(text);
        } else {
            write_bytes(1, data.data(), data.size());
        }
    }
    errorlevel = failed ? 1 : 0;
    return failed ? 1 : 0;
}

// ---- MKLINK ---------------------------------------------------------------------

i32 Interpreter::bi_mklink(const Str& args, const Str&) {
    bool dir = false, hard = false, junction = false;
    std::vector<Str> names;
    for (const Str& w : words(args)) {
        if (w.size() >= 2 && w[0] == u'/') {
            const Str sw = to_upper(w.substr(1));
            if (sw == u"D") dir = true;
            else if (sw == u"H") hard = true;
            else if (sw == u"J") junction = true;
            else {
                usage(S("MKLINK"), true);
                err(S("Invalid switch - \"") + w.substr(1) + S("\".\r\n"));
                errorlevel = 1;
                return 1;
            }
            continue;
        }
        names.push_back(strip_quotes(w));
    }
    if (names.empty()) {
        usage(S("MKLINK"), true);
        errorlevel = 1;
        return 1;
    }
    if (names.size() != 2) {
        syntax_incorrect();
        errorlevel = 1;
        return 1;
    }
    const Str& link = names[0];
    const Str& target = names[1];
    bool ok = false;
    const char* kind = "symbolic link";
    if (hard) {
        kind = "Hardlink";
        ok = h.create_hard_link(link, target);
    } else if (junction) {
        kind = "Junction";
        if (h.create_directory(link)) {
            ok = h.set_junction(link, full(target));
            if (!ok) {
                const u32 e = h.last_error();
                (void)h.remove_directory(link);
                err_system(e);
                errorlevel = 1;
                return 1;
            }
        }
    } else {
        constexpr u32 SYMBOLIC_LINK_FLAG_DIRECTORY = 1, SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE = 2;
        ok = h.create_symbolic_link(link, target,
                                    (dir ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0) | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE);
    }
    if (!ok) {
        err_system(h.last_error());
        errorlevel = 1;
        return 1;
    }
    out(S(kind) + S(" created for ") + link + S(" <<===>> ") + target + S("\r\n"));
    errorlevel = 0;
    return 0;
}

// ---- DIR ------------------------------------------------------------------------

i32 Interpreter::bi_dir(const Str& args_in, const Str&) {
    Str args = args_in;
    if (auto d = h.get_env(u"DIRCMD")) args = u" " + *d + u" " + args;
    bool bare = false, wide = false, wide_columns = false, lower_names = false, recurse = false, separators = true;
    bool short_names = false;
    char16_t time_field = u'W';
    AttrFilter filter;
    struct Key {
        char16_t what;
        bool desc;
    };
    std::vector<Key> order;
    bool sort = false;
    std::vector<Str> targets;
    // Switches may be glued (/b/s) or spaced; "/-c" negates.
    std::vector<Str> tokens;
    for (const Str& w : words(args)) {
        if (!w.empty() && w[0] == u'/') {
            usize i = 0;
            while (i < w.size()) {
                usize e = w.find(u'/', i + 1);
                if (e == Str::npos) e = w.size();
                tokens.push_back(w.substr(i, e - i));
                i = e;
            }
        } else {
            tokens.push_back(w);
        }
    }
    for (const Str& w : tokens) {
        if (w.empty() || w[0] != u'/') {
            targets.push_back(strip_quotes(w));
            continue;
        }
        Str sw = w.substr(1);
        if (sw.empty()) continue;
        const bool neg = sw[0] == u'-';
        if (neg) sw = sw.substr(1);
        if (sw.empty()) continue;
        const char16_t c = upper(sw[0]);
        Str value = sw.substr(1);
        if (!value.empty() && value[0] == u':') value = value.substr(1);
        switch (c) {
            case u'B': bare = !neg; break;
            case u'W': wide = !neg; break;
            case u'D': wide_columns = !neg; break;
            case u'L': lower_names = !neg; break;
            case u'S': recurse = !neg; break;
            case u'C': separators = !neg; break;
            case u'N': break;
            case u'4': break;
            case u'X': short_names = !neg; break;
            case u'P': if (!neg) unimplemented("DIR /P (pause after each screen)"); break;
            case u'Q': if (!neg) unimplemented("DIR /Q (file owner)"); break;
            case u'R': if (!neg) unimplemented("DIR /R (alternate data streams)"); break;
            case u'T': {
                const char16_t t = value.empty() ? u'W' : upper(value[0]);
                if (t != u'C' && t != u'A' && t != u'W') {
                    err(S("Parameter format not correct - \"") + value + S("\".\r\n"));
                    errorlevel = 1;
                    return 1;
                }
                time_field = t;
                break;
            }
            case u'A':
                if (neg) {
                    filter = AttrFilter{};
                    break;
                }
                if (!parse_attr_filter(value, filter)) {
                    err(S("Parameter format not correct - \"") + value + S("\".\r\n"));
                    errorlevel = 1;
                    return 1;
                }
                break;
            case u'O': {
                if (neg) {
                    sort = false;
                    order.clear();
                    break;
                }
                sort = true;
                order.clear();
                bool desc = false;
                for (const char16_t k : value) {
                    if (k == u'-') {
                        desc = true;
                        continue;
                    }
                    const char16_t u = upper(k);
                    if (u != u'N' && u != u'S' && u != u'E' && u != u'D' && u != u'G') {
                        err(S("Parameter format not correct - \"") + Str(1, k) + S("\".\r\n"));
                        errorlevel = 1;
                        return 1;
                    }
                    order.push_back({u, desc});
                    desc = false;
                }
                if (order.empty()) order = {{u'G', false}, {u'N', false}};
                break;
            }
            default:
                err(S("Invalid switch - \"") + sw + S("\".\r\n"));
                errorlevel = 1;
                return 1;
        }
    }
    if (targets.empty()) targets.push_back(S("*"));

    const auto stamp = [&](const FindData& f) {
        return time_field == u'C' ? f.creation : time_field == u'A' ? f.last_access : f.last_write;
    };
    const auto sorted = [&](std::vector<FindData> list) {
        if (!sort) return list;
        std::reverse(list.begin(), list.end());
        const auto ext_of = [](const Str& n) {
            const usize d = n.find_last_of(u'.');
            return d == Str::npos || d == 0 ? Str{} : to_upper(n.substr(d));
        };
        const auto cmp_key = [&](const Key& k, const FindData& a, const FindData& b) -> int {
            switch (k.what) {
                case u'N': {
                    const Str x = to_upper(a.name), y = to_upper(b.name);
                    return x < y ? -1 : x > y ? 1 : 0;
                }
                case u'E': {
                    const Str x = ext_of(a.name), y = ext_of(b.name);
                    return x < y ? -1 : x > y ? 1 : 0;
                }
                case u'S': return a.size < b.size ? -1 : a.size > b.size ? 1 : 0;
                case u'D': return stamp(a) < stamp(b) ? -1 : stamp(a) > stamp(b) ? 1 : 0;
                case u'G': {
                    const bool x = (a.attributes & FA_DIRECTORY) != 0, y = (b.attributes & FA_DIRECTORY) != 0;
                    return x == y ? 0 : x ? -1 : 1;
                }
                default: return 0;
            }
        };
        bool all_desc = true;
        for (const Key& k : order) all_desc = all_desc && k.desc;
        std::stable_sort(list.begin(), list.end(), [&](const FindData& a, const FindData& b) {
            for (const Key& k : order) {
                int c = cmp_key(k, a, b);
                if (k.desc && !all_desc) c = -c;
                if (c != 0) return c < 0;
            }
            return false;
        });
        // A descending order is the ascending one reversed, ties included
        // (dir_cmd probe: /o-s).
        if (all_desc) std::reverse(list.begin(), list.end());
        return list;
    };
    const auto shown_name = [&](const Str& n) { return lower_names ? to_lower(n) : n; };
    const auto size_text = [&](u64 v) { return separators ? grouped(v) : to_str_u(v); };

    // One directory's matching entries.
    const auto list_dir = [&](const Str& dir, const Str& leaf) {
        std::vector<FindData> out_list;
        std::vector<FindData> all;
        if (auto found = h.find_files(join_path(dir, leaf))) all = std::move(*found);
        for (FindData& f : all) {
            if (!passes(filter, f.attributes, FA_HIDDEN | FA_SYSTEM)) continue;
            if (bare && (f.name == u"." || f.name == u"..")) continue;
            out_list.push_back(std::move(f));
        }
        return sorted(std::move(out_list));
    };

    bool printed_header = false;
    u64 total_files = 0, total_bytes = 0, total_dirs = 0;
    bool any_found = false;
    i32 result = 0;
    const Str cur = h.current_directory();
    const auto header = [&](const Str& path) {
        if (printed_header || bare) return;
        printed_header = true;
        const Str root = path.size() >= 3 && path[1] == u':' ? path.substr(0, 3) : cur.substr(0, 3);
        Str label;
        u32 serial = 0;
        if (h.volume_information(root, label, serial)) {
            static const char* kHex = "0123456789ABCDEF";
            Str ser;
            for (int i = 7; i >= 0; --i) {
                ser.push_back(static_cast<char16_t>(kHex[(serial >> (i * 4)) & 0xF]));
                if (i == 4) ser.push_back(u'-');
            }
            out(S(" Volume in drive ") + Str(1, upper(root[0])) + (label.empty() ? S(" has no label.") : S(" is ") + label) +
                S("\r\n Volume Serial Number is ") + ser + S("\r\n"));
        }
    };
    const auto entry_line = [&](const FindData& f) {
        const SystemTime t = h.file_time_to_local(stamp(f));
        Str line = date_text(t, false) + S("  ") + time_text(t, false);
        if ((f.attributes & FA_DIRECTORY) != 0) {
            line += (f.attributes & FA_REPARSE) != 0 ? S("    <JUNCTION>     ") : S("    <DIR>          ");
        } else {
            line += pad_left(size_text(f.size), 18) + u" ";
        }
        if (short_names) line += pad_right(f.short_name, 12) + u" ";
        return line + shown_name(f.name);
    };

    const std::function<void(const Str&, const Str&)> show = [&](const Str& dir, const Str& leaf) {
        const std::vector<FindData> entries = list_dir(dir, leaf);
        u64 files = 0, bytes = 0, dirs = 0;
        if (bare) {
            for (const FindData& f : entries) {
                out((recurse ? join_path(dir, shown_name(f.name)) : shown_name(f.name)) + S("\r\n"));
                any_found = true;
            }
        } else if (!entries.empty() || !recurse) {
            out(S("\r\n Directory of ") + dir + S("\r\n\r\n"));
            if (wide || wide_columns) {
                usize widest = 0;
                std::vector<Str> cells;
                for (const FindData& f : entries) {
                    const Str c = (f.attributes & FA_DIRECTORY) != 0 ? u"[" + shown_name(f.name) + u"]" : shown_name(f.name);
                    widest = std::max(widest, c.size());
                    cells.push_back(c);
                }
                const usize colw = widest + 3;
                usize width = 80;
                if (h.is_console(handle_of(1)))
                    if (auto info = h.console_info(handle_of(1)); info && info->width > 0) width = static_cast<usize>(info->width);
                const usize cols = std::max<usize>(1, (width - 1) / std::max<usize>(colw, 1));
                if (wide_columns) {
                    const usize rows = (cells.size() + cols - 1) / cols;
                    for (usize r = 0; r < rows; ++r) {
                        Str line;
                        for (usize c = 0; c < cols; ++c) {
                            const usize i = c * rows + r;
                            if (i < cells.size()) line += pad_right(cells[i], colw);
                        }
                        out(line + S("\r\n"));
                    }
                } else {
                    Str line;
                    for (usize i = 0; i < cells.size(); ++i) {
                        if ((i + 1) % cols == 0) {
                            out(line + cells[i] + S("\r\n"));
                            line.clear();
                        } else {
                            line += pad_right(cells[i], colw);
                        }
                    }
                    if (!line.empty()) out(line + S("\r\n"));
                }
            } else {
                for (const FindData& f : entries) out(entry_line(f) + S("\r\n"));
            }
            for (const FindData& f : entries) {
                if ((f.attributes & FA_DIRECTORY) != 0) ++dirs;
                else {
                    ++files;
                    bytes += f.size;
                }
            }
            if (!entries.empty()) any_found = true;
            if (!entries.empty() || !recurse)
                if (!entries.empty())
                    out(pad_left(to_str(static_cast<i64>(files)), 16) + S(" File(s)") +
                        pad_left(size_text(bytes), 15) + S(" bytes\r\n"));
        }
        total_files += files;
        total_bytes += bytes;
        total_dirs += dirs;
        if (!recurse) return;
        std::vector<FindData> subs;
        if (auto found = h.find_files(join_path(dir, S("*")))) subs = std::move(*found);
        for (const FindData& s : subs) {
            if ((s.attributes & FA_DIRECTORY) == 0 || s.name == u"." || s.name == u"..") continue;
            if ((s.attributes & FA_REPARSE) != 0) continue;
            show(join_path(dir, s.name), leaf);
        }
    };

    for (const Str& t : targets) {
        Str f = full(t);
        const u32 a = h.file_attributes(f);
        Str dir, leaf;
        if (is_dir(a)) {
            dir = f;
            leaf = S("*");
        } else {
            dir = dir_part(f);
            if (dir.size() > 3 && dir.back() == u'\\') dir.pop_back();
            leaf = leaf_part(f);
            const u32 da = h.file_attributes(dir);
            if (!is_dir(da)) {
                header(f);
                err(S("The system cannot find the file specified.\r\n"));
                errorlevel = 1;
                return 1;
            }
        }
        header(f);
        const bool before = any_found;
        any_found = false;
        show(dir, leaf);
        if (!any_found) {
            if (!bare && recurse) out(S("\r\n"));
            err(S("File Not Found\r\n"));
            result = 1;
        }
        any_found = any_found || before;
    }
    if (!bare && any_found) {
        const Str root = targets.empty() ? cur : full(targets.front());
        const auto free = h.free_bytes(is_dir(h.file_attributes(root)) ? root : dir_part(root));
        if (recurse) {
            out(S("\r\n     Total Files Listed:\r\n") + pad_left(to_str(static_cast<i64>(total_files)), 16) +
                S(" File(s)") + pad_left(size_text(total_bytes), 15) + S(" bytes\r\n"));
        }
        out(pad_left(to_str(static_cast<i64>(total_dirs)), 16) + S(" Dir(s)") + pad_left(size_text(free.value_or(0)), 16) +
            S(" bytes free\r\n"));
    }
    errorlevel = result;
    return result;
}

}  // namespace vitreo::winapi::sysprog::cmd
