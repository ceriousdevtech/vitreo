// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_cmd_interpreter.cpp
/// @brief cmd.exe (winapi/system/sysprog/cmd) against Windows: probe scripts
///        from tools/oracle_probe/cmd/scripts run through the interpreter
///        and their stdout, stderr and exit code are compared byte for byte
///        with tests/oracle_data/cmd/<name>.expected (the real System32
///        cmd.exe). The host double keeps the files of a host temp directory
///        as drive C: (find order by upper-case name, as NTFS lists), an
///        in-memory environment, and runs a child cmd.exe in-process, so
///        pipes, FOR /F 'command' and nested "cmd /c" work as on Windows.
///        The end-to-end run in a capsule is tools/oracle_probe/cmd/oracle.py.

#include <gtest/gtest.h>

#include "winapi/system/sysprog/cmd/cmd.hpp"
#include "winapi/system/sysprog/cmd/cmd_host.hpp"
#include "winapi/system/sysprog/cmd/cmd_text.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi::sysprog::cmd;
namespace fs = std::filesystem;

namespace {

const fs::path kRepo = fs::path(__FILE__).parent_path().parent_path().parent_path().parent_path();
const fs::path kScripts = kRepo / "tests" / "oracle_data" / "cmd" / "scripts";
const fs::path kExpected = kRepo / "tests" / "oracle_data" / "cmd";

struct Stream {
    enum class Kind { Buffer, File, Pipe, Nul } kind = Kind::Buffer;
    std::shared_ptr<std::string> data;  // Buffer / Pipe
    fs::path path;                      // File
    u64 pos = 0;
    bool read_end = false;              // Pipe
    bool writable = true;
};

/// What one fake process tree shares: the drive, the handle table, the
/// processes' exit codes.
struct World {
    fs::path root;
    std::map<Handle, std::shared_ptr<Stream>> handles;
    Handle next = 0x100;
    std::map<Handle, u32> exits;
    Handle add(std::shared_ptr<Stream> s) {
        handles[next] = std::move(s);
        return next++;
    }
};

class FakeHost final : public CmdHost {
public:
    FakeHost(World& w, Str line, std::map<Str, Str> env, Str cwd, Handle in, Handle out, Handle err)
        : w_(w), line_(std::move(line)), env_(std::move(env)), cwd_(std::move(cwd)) {
        std_[0] = in;
        std_[1] = out;
        std_[2] = err;
    }
    std::map<Str, Str> env_;

    bool is_64bit() const override { return true; }
    Str command_line() override { return line_; }
    Str module_path() override { return S("C:\\Windows\\System32\\cmd.exe"); }
    u32 last_error() override { return err_; }
    Handle std_handle(int which) override { return std_[which]; }
    void set_std_handle(int which, Handle h) override { std_[which] = h; }
    bool is_console(Handle) override { return false; }
    u32 file_type(Handle h) override {
        auto s = stream(h);
        return s && s->kind == Stream::Kind::File ? 1u : 3u;
    }
    u32 console_output_cp() override { return 437; }
    u32 console_input_cp() override { return 437; }
    bool write_console(Handle, const Str&) override { return false; }
    std::optional<Str> read_console_line(Handle) override { return std::nullopt; }
    bool read_console_key(Handle) override { return false; }
    void flush_console_input(Handle) override {}
    std::optional<ConsoleInfo> console_info(Handle) override { return std::nullopt; }
    bool clear_console(Handle, u16) override { return false; }
    bool set_console_colors(Handle, u16) override { return false; }
    bool set_console_title(const Str&) override { return true; }
    Str console_title() override { return {}; }

    Handle create_file(const Str& path, u32 access, u32, u32 disposition, u32, bool) override {
        auto s = std::make_shared<Stream>();
        if (iequals(leaf_part(path), S("nul"))) {
            s->kind = Stream::Kind::Nul;
            return w_.add(s);
        }
        const fs::path p = host(path);
        std::error_code ec;
        const bool exists = fs::exists(p, ec);
        if (!fs::is_directory(p.parent_path(), ec)) return fail(3);
        if (exists && fs::is_directory(p, ec)) return fail(5);
        s->kind = Stream::Kind::File;
        s->path = p;
        s->writable = (access & 0x40000000u) != 0;
        if (disposition == 3 /* OPEN_EXISTING */ && !exists) return fail(2);
        if (disposition == 2 /* CREATE_ALWAYS */ || (disposition == 4 && !exists)) std::ofstream(p, std::ios::binary).close();
        return w_.add(s);
    }
    bool read_file(Handle h, std::vector<u8>& buffer, u32 max, u32& got) override {
        got = 0;
        auto s = stream(h);
        if (!s) return fail(6) != 0;
        buffer.clear();
        if (s->kind == Stream::Kind::Nul) return true;
        if (s->kind == Stream::Kind::File) {
            std::ifstream f(s->path, std::ios::binary);
            f.seekg(static_cast<std::streamoff>(s->pos));
            buffer.resize(max);
            f.read(reinterpret_cast<char*>(buffer.data()), max);
            got = static_cast<u32>(f.gcount());
            buffer.resize(got);
            s->pos += got;
            return true;
        }
        std::string& d = *s->data;
        const usize n = std::min<usize>(max, d.size() - s->pos);
        if (n == 0) return fail(109) != 0;  // ERROR_BROKEN_PIPE: the writer finished
        buffer.assign(d.begin() + static_cast<std::ptrdiff_t>(s->pos), d.begin() + static_cast<std::ptrdiff_t>(s->pos + n));
        s->pos += n;
        got = static_cast<u32>(n);
        return true;
    }
    bool write_file(Handle h, const u8* bytes, usize size) override {
        auto s = stream(h);
        if (!s) return fail(6) != 0;
        if (s->kind == Stream::Kind::Nul) return true;
        if (s->kind == Stream::Kind::File) {
            std::fstream f(s->path, std::ios::binary | std::ios::in | std::ios::out);
            f.seekp(static_cast<std::streamoff>(s->pos));
            f.write(reinterpret_cast<const char*>(bytes), static_cast<std::streamsize>(size));
            s->pos += size;
            return true;
        }
        s->data->append(reinterpret_cast<const char*>(bytes), size);
        return true;
    }
    bool seek_end(Handle h) override {
        auto s = stream(h);
        std::error_code ec;
        if (s && s->kind == Stream::Kind::File) s->pos = fs::file_size(s->path, ec);
        return true;
    }
    bool seek(Handle h, u64 offset) override {
        if (auto s = stream(h)) s->pos = offset;
        return true;
    }
    std::optional<u64> file_size(Handle h) override {
        auto s = stream(h);
        std::error_code ec;
        if (s && s->kind == Stream::Kind::File) return fs::file_size(s->path, ec);
        return std::nullopt;
    }
    void close_handle(Handle h) override {
        if (h < 0x100 || w_.exits.count(h) != 0) return;
        w_.handles.erase(h);
    }
    Handle duplicate_handle(Handle h, bool) override {
        auto s = stream(h);
        if (!s) return fail(6);
        return w_.add(s);
    }
    bool create_pipe(Handle& r, Handle& wr) override {
        auto data = std::make_shared<std::string>();
        auto rs = std::make_shared<Stream>();
        rs->kind = Stream::Kind::Pipe;
        rs->data = data;
        rs->read_end = true;
        auto ws = std::make_shared<Stream>(*rs);
        ws->read_end = false;
        r = w_.add(rs);
        wr = w_.add(ws);
        return true;
    }
    void set_inherit(Handle, bool) override {}

    std::vector<u8> encode(u32, const Str& text) override {
        std::vector<u8> out;
        for (const char16_t c : text) out.push_back(static_cast<u8>(c < 0x100 ? c : '?'));
        return out;
    }
    Str decode(u32, const u8* bytes, usize size) override {
        Str out;
        for (usize i = 0; i < size; ++i) out.push_back(static_cast<char16_t>(bytes[i]));
        return out;
    }

    std::optional<std::vector<FindData>> find_files(const Str& pattern) override {
        const Str dir = dir_part(pattern);
        const Str leaf = leaf_part(pattern);
        const fs::path d = host(dir.empty() ? S(".") : dir);
        std::error_code ec;
        if (!fs::is_directory(d, ec)) return failn(3);
        std::vector<FindData> out;
        const auto add = [&](const std::string& name, const fs::path& p) {
            FindData f;
            f.name = S(name);
            const bool is_dir = fs::is_directory(p, ec);
            f.attributes = is_dir ? 0x10u : 0x20u;
            f.size = is_dir ? 0 : fs::file_size(p, ec);
            out.push_back(f);
        };
        if (!has_wildcards(leaf)) {
            const fs::path p = host(pattern);  // the stored case of the name
            if (!fs::exists(p, ec)) return failn(2);
            add(p.filename().string(), p);
            return out;
        }
        if (wild_match(leaf, S("."))) add(".", d);
        if (wild_match(leaf, S(".."))) add("..", d);
        std::vector<std::string> names;
        for (const auto& e : fs::directory_iterator(d, ec)) names.push_back(e.path().filename().string());
        std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
            return narrow(to_upper(S(a))) < narrow(to_upper(S(b)));
        });
        for (const auto& n : names)
            if (wild_match(leaf, S(n))) add(n, d / n);
        if (out.empty()) return failn(2);
        return out;
    }
    u32 file_attributes(const Str& path) override {
        std::error_code ec;
        const fs::path p = host(path);
        if (!fs::exists(p, ec)) {
            err_ = 2;
            return 0xFFFFFFFFu;
        }
        return fs::is_directory(p, ec) ? 0x10u : 0x20u;
    }
    Str full_path(const Str& path) override {
        Str p = path;
        for (auto& c : p) if (c == u'/') c = u'\\';
        if (p.size() < 2 || p[1] != u':') p = p.size() && p[0] == u'\\' ? cwd_.substr(0, 2) + p : join_path(cwd_, p);
        // Normalize "." and "..".
        std::vector<Str> parts;
        for (const Str& seg : split(p.substr(3), u'\\')) {
            if (seg.empty() || seg == u".") continue;
            if (seg == u"..") {
                if (!parts.empty()) parts.pop_back();
                continue;
            }
            parts.push_back(seg);
        }
        Str out = p.substr(0, 3);
        for (usize i = 0; i < parts.size(); ++i) out += (i ? S("\\") : Str{}) + parts[i];
        if (!path.empty() && (path.back() == u'\\') && out.back() != u'\\') out.push_back(u'\\');
        return out;
    }
    Str short_path(const Str& path) override { return full_path(path); }
    Str long_path(const Str& path) override { return full_path(path); }
    Str current_directory() override { return cwd_; }
    bool set_current_directory(const Str& path) override {
        const Str f = full_path(path);
        std::error_code ec;
        if (!fs::is_directory(host(f), ec)) return fail(fs::exists(host(f), ec) ? 267 : 2) != 0;
        cwd_ = f.size() > 3 && f.back() == u'\\' ? f.substr(0, f.size() - 1) : f;
        return true;
    }
    bool create_directory(const Str& path) override {
        std::error_code ec;
        if (fs::exists(host(path), ec)) return fail(183) != 0;
        return fs::create_directory(host(path), ec) || fail(3) != 0;
    }
    bool remove_directory(const Str& path) override {
        std::error_code ec;
        const fs::path p = host(path);
        if (!fs::exists(p, ec)) return fail(2) != 0;
        if (!fs::is_directory(p, ec)) return fail(267) != 0;
        if (!fs::is_empty(p, ec)) return fail(145) != 0;
        return fs::remove(p, ec) || fail(5) != 0;
    }
    bool delete_file(const Str& path) override {
        std::error_code ec;
        if (!fs::exists(host(path), ec)) return fail(2) != 0;
        return fs::remove(host(path), ec) || fail(5) != 0;
    }
    bool move_file(const Str& from, const Str& to, u32 flags) override {
        std::error_code ec;
        if (!fs::exists(host(from), ec)) return fail(2) != 0;
        if (fs::exists(host(to), ec) && (flags & 1) == 0) return fail(183) != 0;
        fs::rename(host(from), host(to), ec);
        return !ec || fail(5) != 0;
    }
    bool copy_file(const Str& from, const Str& to) override {
        std::error_code ec;
        if (!fs::exists(host(from), ec)) return fail(2) != 0;
        fs::copy_file(host(from), host(to), fs::copy_options::overwrite_existing, ec);
        return !ec || fail(5) != 0;
    }
    bool set_file_attributes(const Str&, u32) override { return true; }
    bool create_hard_link(const Str&, const Str&) override { return fail(1) != 0; }
    bool create_symbolic_link(const Str&, const Str&, u32) override { return fail(1314) != 0; }
    bool set_junction(const Str&, const Str&) override { return fail(1) != 0; }
    bool volume_information(const Str&, Str& label, u32& serial) override {
        label.clear();
        serial = 0x12345678;
        return true;
    }
    std::optional<u64> free_bytes(const Str&) override { return 1000; }
    u32 drive_type(const Str&) override { return 3; }

    std::optional<Str> get_env(const Str& name) override {
        const auto it = env_.find(to_upper(name));
        if (it == env_.end()) return std::nullopt;
        return it->second.substr(it->second.find(u'=', 1) + 1);
    }
    bool set_env(const Str& name, const std::optional<Str>& value) override {
        if (value) env_[to_upper(name)] = name + u"=" + *value;
        else env_.erase(to_upper(name));
        return true;
    }
    std::vector<Str> environment() override {
        std::vector<Str> out;
        for (const auto& [k, v] : env_) out.push_back(v);
        return out;
    }

    Handle create_process(const ProcessRequest& r, u32& pid) override {
        pid = 1;
        if (!iequals(leaf_part(r.application), S("cmd.exe"))) return fail(2);
        // A child cmd.exe, run to completion now with a copy of this
        // process's environment and the current standard handles.
        FakeHost child(w_, r.command_line, env_, cwd_, std_[0], std_[1], std_[2]);
        const u32 code = run_cmd(child);
        const Handle p = w_.next++;
        w_.exits[p] = code;
        return p;
    }
    std::optional<Handle> shell_execute(const ShellRequest&) override {
        err_ = 2;
        return std::nullopt;
    }
    void wait(Handle) override {}
    u32 exit_code(Handle h) override { return w_.exits.count(h) ? w_.exits[h] : 1; }
    u16 image_subsystem(const Str& path) override { return iends_with(path, S(".exe")) ? 3 : 0; }

    std::optional<Str> reg_query(u64, const Str&, const Str&, u32*) override { return std::nullopt; }
    u32 reg_set_default(u64, const Str&, const Str&) override { return 5; }
    u32 reg_delete_key(u64, const Str&) override { return 2; }
    std::vector<Str> reg_subkeys(u64, const Str&) override { return {}; }
    SystemTime local_time() override { return SystemTime{2026, 11, 5, 27, 17, 25, 0, 0}; }
    bool set_local_time(const SystemTime&) override { return fail(1314) != 0; }
    SystemTime file_time_to_local(u64) override { return local_time(); }
    Str locale_info(u32) override { return {}; }
    int compare_string(const Str& a, const Str& b, bool ignore_case) override {
        const Str x = ignore_case ? to_upper(a) : a, y = ignore_case ? to_upper(b) : b;
        return x < y ? -1 : x > y ? 1 : 0;
    }
    Str system_message(u32 error) override {
        static const std::map<u32, const char*> kText = {
            {2, "The system cannot find the file specified."}, {3, "The system cannot find the path specified."},
            {5, "Access is denied."}, {145, "The directory is not empty."}, {183, "Cannot create a file when that file already exists."},
            {267, "The directory name is invalid."}};
        const auto it = kText.find(error);
        return it == kText.end() ? Str{} : S(it->second) + S("\r\n");
    }
    void os_version(u32& a, u32& b, u32& c) override { a = 10, b = 0, c = 26200; }
    void sleep(u32) override {}
    u64 tick_count() override { return 1; }

private:
    std::shared_ptr<Stream> stream(Handle h) {
        const auto it = w_.handles.find(h);
        return it == w_.handles.end() ? nullptr : it->second;
    }
    fs::path host(const Str& win) {
        const Str f = full_path(win);
        fs::path p = w_.root;
        for (const Str& seg : split(f.substr(3), u'\\'))
            if (!seg.empty()) p /= narrow(seg);
        // Case-insensitive lookup of each existing component.
        fs::path fixed = w_.root;
        std::error_code ec;
        for (const auto& comp : fs::relative(p, w_.root, ec)) {
            fs::path next = fixed / comp;
            if (!fs::exists(next, ec) && fs::is_directory(fixed, ec)) {
                for (const auto& e : fs::directory_iterator(fixed, ec))
                    if (iequals(S(e.path().filename().string()), S(comp.string()))) next = e.path();
            }
            fixed = next;
        }
        return fixed;
    }
    Handle fail(u32 e) {
        err_ = e;
        return 0;
    }
    std::optional<std::vector<FindData>> failn(u32 e) {
        err_ = e;
        return std::nullopt;
    }

    World& w_;
    Str line_;
    Str cwd_;
    Handle std_[3] = {};
    u32 err_ = 0;
};

std::string read_all(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

struct Expected {
    std::string out, err;
    u32 code = 0;
};

/// Parse "#stdout <n>\n<bytes>\n#stderr <n>\n<bytes>\n#exit <code>\n".
Expected expected_of(const std::string& name) {
    const std::string t = read_all(kExpected / (name + ".expected"));
    Expected e;
    usize at = 0;
    const auto section = [&](const char* tag) {
        const std::string head = std::string("#") + tag + " ";
        EXPECT_EQ(t.compare(at, head.size(), head), 0) << name;
        at += head.size();
        const usize nl = t.find('\n', at);
        const usize n = std::stoul(t.substr(at, nl - at));
        at = nl + 1;
        std::string body = t.substr(at, n);
        at += n + 1;
        return body;
    };
    e.out = section("stdout");
    e.err = section("stderr");
    e.code = static_cast<u32>(std::stoul(t.substr(at + 6)));
    return e;
}

/// Run a probe the way oracle.py does: cmd /d /c C:\vcmdprobe\scripts\<name>.bat
/// from C:\vcmdprobe\work\<name>, stdin empty.
Expected run_probe(const std::string& name) {
    World w;
    std::mt19937_64 rng(std::random_device{}());
    w.root = fs::temp_directory_path() / ("vitreo_cmd_test_" + std::to_string(rng()));
    fs::create_directories(w.root / "vcmdprobe" / "scripts");
    fs::create_directories(w.root / "vcmdprobe" / "work" / name);
    fs::create_directories(w.root / "Windows" / "System32");
    std::ofstream(w.root / "Windows" / "System32" / "cmd.exe").put('M');
    for (const auto& e : fs::directory_iterator(kScripts)) {
        std::string data = read_all(e.path()), crlf;
        for (const char c : data) {
            if (c == '\n') crlf += '\r';
            crlf += c;
        }
        std::ofstream(w.root / "vcmdprobe" / "scripts" / e.path().filename(), std::ios::binary) << crlf;
    }
    auto out = std::make_shared<Stream>();
    out->data = std::make_shared<std::string>();
    auto err = std::make_shared<Stream>();
    err->data = std::make_shared<std::string>();
    auto in = std::make_shared<Stream>();
    in->kind = Stream::Kind::Nul;
    const Handle hin = w.add(in), hout = w.add(out), herr = w.add(err);
    std::map<Str, Str> env;
    const auto put = [&](const char* k, const char* v) { env[to_upper(S(k))] = S(k) + u"=" + S(v); };
    put("ComSpec", "C:\\Windows\\system32\\cmd.exe");
    put("PATH", "C:\\Windows\\system32;C:\\Windows");
    put("PATHEXT", ".COM;.EXE;.BAT;.CMD;.VBS;.VBE;.JS;.JSE;.WSF;.WSH;.MSC");
    put("SystemRoot", "C:\\Windows");
    const Str line = S("\"C:\\Windows\\System32\\cmd.exe\" /d /c C:\\vcmdprobe\\scripts\\") + S(name) + S(".bat");
    FakeHost host(w, line, env, S("C:\\vcmdprobe\\work\\") + S(name), hin, hout, herr);
    Expected got;
    got.code = run_cmd(host);
    got.out = *out->data;
    got.err = *err->data;
    std::error_code ec;
    fs::remove_all(w.root, ec);
    return got;
}

class CmdProbe : public ::testing::TestWithParam<const char*> {};

TEST_P(CmdProbe, MatchesWindowsByteForByte) {
    const std::string name = GetParam();
    const Expected want = expected_of(name);
    const Expected got = run_probe(name);
    EXPECT_EQ(got.out, want.out) << name << " stdout";
    EXPECT_EQ(got.err, want.err) << name << " stderr";
    EXPECT_EQ(got.code, want.code) << name << " exit code";
}

// The probes whose behaviour does not depend on the console, the locale's
// string collation, dates, volume data or programs other than cmd.exe.
INSTANTIATE_TEST_SUITE_P(Probes, CmdProbe,
                         ::testing::Values("echo_basic", "echo_on", "echo_on2", "vars", "vars_err", "set_cmd",
                                           "set_a", "delayed", "continuation", "special", "setlocal_cmd",
                                           "call_goto", "call_other", "exitcodes", "redirect", "redir_el",
                                           "pipes", "for_f", "unknown_cmd", "if_err1", "if_err2", "if_err3",
                                           "if_err4", "if_err5", "paren_err", "goto_err", "pathop_err",
                                           "pipe_err", "amp_err", "redir_err", "cd_cmd", "dir_cmd"));

}  // namespace
