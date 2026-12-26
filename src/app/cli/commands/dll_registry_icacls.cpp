// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// DLL registry part: icacls.exe's guest operations (sysprog/icacls), each a
// call of the guest-visible export Windows' icacls uses, made from the thread
// running the icacls.exe process.

#include "dll_registry_guest_calls.hpp"

#include "winapi/system/ntdll/nls/string_conv.hpp"

#include "winapi/system/sysprog/icacls/icacls.hpp"

#include <algorithm>

namespace vitreo::cli {

namespace {

using winapi::sysprog::icacls::Bytes;
using winapi::sysprog::icacls::Entry;
using winapi::sysprog::icacls::Str;

class GuestIcaclsHost final : public winapi::sysprog::icacls::IcaclsHost, public GuestProgramCalls {
public:
    using GuestProgramCalls::GuestProgramCalls;

    std::vector<Str> arguments() override {
        std::vector<std::u16string> argv;
        const std::u16string line = read_wide_z(call("kernel32.dll", "GetCommandLineW", {}));
        const auto module = winapi::utf8_to_utf16(ctx_.module_mgr.main_module_path());
        ctx_.shell_mgr.command_line_to_argv(line, std::u16string(module.begin(), module.end()), argv);
        return argv;
    }
    bool stdout_is_console() override {
        const Mark m(*this);
        const GuestAddr mode = take(4);
        return call("kernel32.dll", "GetConsoleMode", {std_handle(1), mode}) != 0;
    }
    void write_console(const Str& text) override {
        for (usize at = 0; at < text.size(); at += 4096) {
            const Mark m(*this);
            const Str part = text.substr(at, 4096);
            const GuestAddr buf = wide(part);
            const GuestAddr n = take(4);
            if (buf == 0 || n == 0) return;
            (void)call("kernel32.dll", "WriteConsoleW", {std_handle(1), buf, part.size(), n, 0});
        }
    }
    void write_bytes(int stream, const Bytes& bytes) override {
        const u64 h = std_handle(stream);
        for (usize at = 0; at < bytes.size(); at += 8192) {
            const Mark m(*this);
            const usize n = std::min<usize>(8192, bytes.size() - at);
            const GuestAddr buf = take(static_cast<u32>(n));
            const GuestAddr got = take(4);
            if (buf == 0 || got == 0) return;
            for (usize i = 0; i < n; ++i) (void)memory_.write_u8(buf + i, bytes[at + i]);
            (void)call("kernel32.dll", "WriteFile", {h, buf, n, got, 0});
        }
    }
    Bytes to_acp(const Str& text) override {
        Bytes out;
        for (usize at = 0; at < text.size(); at += 4096) {
            const Mark m(*this);
            const Str part = text.substr(at, 4096);
            const GuestAddr src = wide(part);
            const u32 cap = static_cast<u32>(part.size() * 4 + 4);
            const GuestAddr dst = take(cap);
            if (src == 0 || dst == 0) break;
            const u64 n = call("kernel32.dll", "WideCharToMultiByte", {0 /* CP_ACP */, 0, src, part.size(), dst, cap, 0, 0});
            for (u64 i = 0; i < n; ++i) out.push_back(memory_.read_u8(dst + i).value_or(0));
        }
        return out;
    }
    Str system_message(u32 code) override {
        constexpr u64 FROM_SYSTEM = 0x1000, IGNORE_INSERTS = 0x200;
        const Mark m(*this);
        const GuestAddr buf = take(2048);
        if (buf == 0) return {};
        const u64 n = call("kernel32.dll", "FormatMessageW", {FROM_SYSTEM | IGNORE_INSERTS, 0, code, 0, buf, 1024, 0});
        return read_wide(buf, n);
    }

    u64 open(const Str& path, bool write, bool no_follow, u32& error) override {
        constexpr u64 READ_CONTROL = 0x20000, WRITE_DAC = 0x40000, WRITE_OWNER = 0x80000;
        constexpr u64 SHARE_ALL = 0x7, OPEN_EXISTING = 3, BACKUP_SEMANTICS = 0x02000000, OPEN_REPARSE = 0x00200000;
        const Mark m(*this);
        const GuestAddr name = wide(path);
        const u64 access = READ_CONTROL | (write ? WRITE_DAC | WRITE_OWNER : 0);
        const u64 flags = BACKUP_SEMANTICS | (no_follow ? OPEN_REPARSE : 0);
        const u64 h = call("kernel32.dll", "CreateFileW", {name, access, SHARE_ALL, 0, OPEN_EXISTING, flags, 0});
        if (h == 0 || h == invalid()) {
            error = last_error();
            return 0;
        }
        return h;
    }
    void close(u64 handle) override { (void)call("kernel32.dll", "CloseHandle", {handle}); }
    std::optional<Bytes> get_security(u64 handle, u32 info, u32& error) override {
        constexpr u64 SE_FILE_OBJECT = 1;
        const Mark m(*this);
        const GuestAddr sd_out = take(8);
        if (sd_out == 0) return std::nullopt;
        (void)memory_.write_u64(sd_out, 0);
        const u64 r = call("advapi32.dll", "GetSecurityInfo", {handle, SE_FILE_OBJECT, info, 0, 0, 0, 0, sd_out});
        if (r != 0) {
            error = static_cast<u32>(r);
            return std::nullopt;
        }
        const u64 sd = read_ptr(sd_out);
        const u64 len = call("advapi32.dll", "GetSecurityDescriptorLength", {sd});
        Bytes out(len);
        for (u64 i = 0; i < len; ++i) out[i] = memory_.read_u8(sd + i).value_or(0);
        (void)call("kernel32.dll", "LocalFree", {sd});
        return out;
    }
    u32 set_security(u64 handle, u32 info, const Bytes* owner, const Bytes* dacl, const Bytes* sacl) override {
        constexpr u64 SE_FILE_OBJECT = 1;
        const Mark m(*this);
        const GuestAddr o = owner ? copy(*owner) : 0;
        const GuestAddr d = dacl ? copy(*dacl) : 0;
        const GuestAddr s = sacl ? copy(*sacl) : 0;
        return static_cast<u32>(call("advapi32.dll", "SetSecurityInfo", {handle, SE_FILE_OBJECT, info, o, 0, d, s}));
    }

    std::optional<Bytes> lookup_name(const Str& name, u32& error) override {
        const Mark m(*this);
        const GuestAddr n = wide(name);
        const GuestAddr sid = take(68);
        const GuestAddr cb = take(4);
        const GuestAddr dom = take(512);
        const GuestAddr cch = take(4);
        const GuestAddr use = take(4);
        if (n == 0 || sid == 0 || dom == 0) return std::nullopt;
        (void)memory_.write_u32(cb, 68);
        (void)memory_.write_u32(cch, 256);
        if (call("advapi32.dll", "LookupAccountNameW", {0, n, sid, cb, dom, cch, use}) == 0) {
            error = last_error();
            return std::nullopt;
        }
        return read_sid(sid);
    }
    std::optional<Str> lookup_sid(const Bytes& sid) override {
        const Mark m(*this);
        const GuestAddr s = copy(sid);
        const GuestAddr name = take(512);
        const GuestAddr ncch = take(4);
        const GuestAddr dom = take(512);
        const GuestAddr dcch = take(4);
        const GuestAddr use = take(4);
        if (s == 0 || name == 0 || dom == 0) return std::nullopt;
        (void)memory_.write_u32(ncch, 256);
        (void)memory_.write_u32(dcch, 256);
        if (call("advapi32.dll", "LookupAccountSidW", {0, s, name, ncch, dom, dcch, use}) == 0) return std::nullopt;
        const Str d = read_wide_z(dom);
        const Str nm = read_wide_z(name);
        return d.empty() ? nm : d + u"\\" + nm;
    }
    Str sid_string(const Bytes& sid) override {
        const Mark m(*this);
        const GuestAddr s = copy(sid);
        const GuestAddr out = take(8);
        if (s == 0 || out == 0) return {};
        (void)memory_.write_u64(out, 0);
        if (call("advapi32.dll", "ConvertSidToStringSidW", {s, out}) == 0) return {};
        const u64 str = read_ptr(out);
        Str text = read_wide_z(str);
        (void)call("kernel32.dll", "LocalFree", {str});
        return text;
    }
    std::optional<Bytes> string_sid(const Str& text, u32& error) override {
        const Mark m(*this);
        const GuestAddr t = wide(text);
        const GuestAddr out = take(8);
        if (t == 0 || out == 0) return std::nullopt;
        (void)memory_.write_u64(out, 0);
        if (call("advapi32.dll", "ConvertStringSidToSidW", {t, out}) == 0) {
            error = last_error();
            return std::nullopt;
        }
        const u64 sid = read_ptr(out);
        Bytes b = read_sid(sid);
        (void)call("kernel32.dll", "LocalFree", {sid});
        return b;
    }
    Str sd_string(const Bytes& sd, u32 info) override {
        const Mark m(*this);
        const GuestAddr s = copy(sd);
        const GuestAddr out = take(8);
        if (s == 0 || out == 0) return {};
        (void)memory_.write_u64(out, 0);
        if (call("advapi32.dll", "ConvertSecurityDescriptorToStringSecurityDescriptorW", {s, 1, info, out, 0}) == 0)
            return {};
        const u64 str = read_ptr(out);
        Str text = read_wide_z(str);
        (void)call("kernel32.dll", "LocalFree", {str});
        return text;
    }
    std::optional<Bytes> string_sd(const Str& text, u32& error) override {
        const Mark m(*this);
        const GuestAddr t = wide(text);
        const GuestAddr out = take(8);
        const GuestAddr len = take(4);
        if (t == 0 || out == 0 || len == 0) return std::nullopt;
        (void)memory_.write_u64(out, 0);
        if (call("advapi32.dll", "ConvertStringSecurityDescriptorToSecurityDescriptorW", {t, 1, out, len}) == 0) {
            error = last_error();
            return std::nullopt;
        }
        const u64 sd = read_ptr(out);
        const u32 n = memory_.read_u32(len).value_or(0);
        Bytes b(n);
        for (u32 i = 0; i < n; ++i) b[i] = memory_.read_u8(sd + i).value_or(0);
        (void)call("kernel32.dll", "LocalFree", {sd});
        return b;
    }

    std::optional<std::vector<Entry>> find(const Str& pattern, u32& error) override {
        constexpr u32 kFindData = 592;  // sizeof(WIN32_FIND_DATAW)
        const Mark m(*this);
        const GuestAddr p = wide(pattern);
        const GuestAddr fd = take(kFindData);
        if (p == 0 || fd == 0) return std::nullopt;
        const u64 h = call("kernel32.dll", "FindFirstFileW", {p, fd});
        if (h == invalid() || h == 0) {
            error = last_error();
            return std::nullopt;
        }
        std::vector<Entry> out;
        do {
            Entry e;
            e.name = read_wide_z(fd + 44);
            e.directory = (memory_.read_u32(fd).value_or(0) & 0x10) != 0;
            if (e.name != u"." && e.name != u"..") out.push_back(std::move(e));
        } while (call("kernel32.dll", "FindNextFileW", {h, fd}) != 0);
        (void)call("kernel32.dll", "FindClose", {h});
        return out;
    }
    u32 attributes(const Str& path, u32& error) override {
        const Mark m(*this);
        const u32 a = static_cast<u32>(call("kernel32.dll", "GetFileAttributesW", {wide(path)}));
        if (a == 0xFFFFFFFFu) error = last_error();
        return a;
    }
    std::optional<Bytes> read_file(const Str& path, Str& crt_error) override {
        constexpr u64 GENERIC_READ = 0x80000000ull, SHARE_RW = 0x3, OPEN_EXISTING = 3;
        const Mark m(*this);
        const u64 h = call("kernel32.dll", "CreateFileW", {wide(path), GENERIC_READ, SHARE_RW, 0, OPEN_EXISTING, 0, 0});
        if (h == 0 || h == invalid()) {
            crt_error = errno_text(last_error());
            return std::nullopt;
        }
        Bytes out;
        const GuestAddr buf = take(8192);
        const GuestAddr got = take(4);
        while (buf != 0 && got != 0) {
            if (call("kernel32.dll", "ReadFile", {h, buf, 8192, got, 0}) == 0) break;
            const u32 n = memory_.read_u32(got).value_or(0);
            if (n == 0) break;
            for (u32 i = 0; i < n; ++i) out.push_back(memory_.read_u8(buf + i).value_or(0));
        }
        (void)call("kernel32.dll", "CloseHandle", {h});
        return out;
    }
    bool write_file(const Str& path, const Bytes& bytes, Str& crt_error) override {
        constexpr u64 GENERIC_WRITE = 0x40000000ull, CREATE_ALWAYS = 2;
        const Mark m(*this);
        const u64 h = call("kernel32.dll", "CreateFileW", {wide(path), GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0x80, 0});
        if (h == 0 || h == invalid()) {
            crt_error = errno_text(last_error());
            return false;
        }
        for (usize at = 0; at < bytes.size(); at += 8192) {
            const Mark inner(*this);
            const usize n = std::min<usize>(8192, bytes.size() - at);
            const GuestAddr buf = take(static_cast<u32>(n));
            const GuestAddr got = take(4);
            if (buf == 0 || got == 0) break;
            for (usize i = 0; i < n; ++i) (void)memory_.write_u8(buf + i, bytes[at + i]);
            (void)call("kernel32.dll", "WriteFile", {h, buf, n, got, 0});
        }
        (void)call("kernel32.dll", "CloseHandle", {h});
        return true;
    }

private:
    [[nodiscard]] u64 invalid() const { return is64_ ? ~0ull : 0xFFFFFFFFull; }
    u64 std_handle(int stream) {
        return call("kernel32.dll", "GetStdHandle", {stream == 2 ? (is64_ ? ~0ull - 11 : 0xFFFFFFF4ull)
                                                                 : (is64_ ? ~0ull - 10 : 0xFFFFFFF5ull)});
    }
    u32 last_error() { return static_cast<u32>(call("kernel32.dll", "GetLastError", {})); }
    Str read_wide_z(u64 at) {
        Str s;
        for (u64 i = 0; at != 0 && i < 32768; ++i) {
            const u16 c = memory_.read_u16(static_cast<GuestAddr>(at + i * 2)).value_or(0);
            if (c == 0) break;
            s.push_back(static_cast<char16_t>(c));
        }
        return s;
    }
    Bytes read_sid(u64 at) {
        const u8 count = memory_.read_u8(static_cast<GuestAddr>(at + 1)).value_or(0);
        Bytes b(8 + 4u * count);
        for (usize i = 0; i < b.size(); ++i) b[i] = memory_.read_u8(static_cast<GuestAddr>(at + i)).value_or(0);
        return b;
    }
    GuestAddr copy(const Bytes& b) {
        const GuestAddr at = take(static_cast<u32>(std::max<usize>(b.size(), 1)));
        for (usize i = 0; at != 0 && i < b.size(); ++i) (void)memory_.write_u8(at + i, b[i]);
        return at;
    }
    /// The C runtime's strerror text for the errno a Win32 error maps to.
    static Str errno_text(u32 win32) {
        switch (win32) {
            case 2: case 3: case 15: case 18: return u"No such file or directory";
            case 5: case 19: case 32: case 33: return u"Permission denied";
            case 80: case 183: return u"File exists";
            default: return u"Invalid argument";
        }
    }
};

}  // namespace

u32 run_icacls_program(RuntimeContext& ctx, GuestMemory& memory, bool is_64bit) {
    GuestIcaclsHost host(ctx, memory, is_64bit);
    if (!host.usable()) return 1;
    return winapi::sysprog::icacls::run_icacls(host);
}

}  // namespace vitreo::cli
