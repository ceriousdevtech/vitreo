// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// DLL registry part: cmd.exe's guest operations (sysprog/cmd/cmd_host.hpp),
// each a call of the guest-visible export it names, made from the thread
// running the cmd.exe process.

#include "dll_registry_internal.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/guest_text.hpp"
#include "winapi/system/sysprog/cmd/cmd.hpp"
#include "winapi/system/sysprog/cmd/cmd_host.hpp"
#include "winapi/system/sysprog/cmd/cmd_text.hpp"

#include <vector>

namespace vitreo::cli {

namespace {

using winapi::sysprog::cmd::ConsoleInfo;
using winapi::sysprog::cmd::FindData;
using winapi::sysprog::cmd::Handle;
using winapi::sysprog::cmd::kInvalidHandle;
using winapi::sysprog::cmd::ProcessRequest;
using winapi::sysprog::cmd::ShellRequest;
using winapi::sysprog::cmd::Str;
using winapi::sysprog::cmd::SystemTime;

class GuestCmdHost final : public winapi::sysprog::cmd::CmdHost {
public:
    GuestCmdHost(RuntimeContext& ctx, GuestMemory& memory, bool is64) : ctx_(ctx), memory_(memory), is64_(is64) {
        arena_ = static_cast<GuestAddr>(ctx_.vmm.virtual_alloc(0, kArena, 0x3000, 0x04));
    }
    ~GuestCmdHost() override {
        if (arena_ != 0) (void)ctx_.vmm.virtual_free_internal(arena_);
    }
    GuestCmdHost(const GuestCmdHost&) = delete;
    GuestCmdHost& operator=(const GuestCmdHost&) = delete;

    [[nodiscard]] bool usable() const { return arena_ != 0 && static_cast<bool>(ctx_.system_program_call); }

    [[nodiscard]] bool is_64bit() const override { return is64_; }
    Str command_line() override { return read_wide(call("kernel32.dll", "GetCommandLineW", {})); }
    Str module_path() override {
        Mark m(*this);
        const GuestAddr buf = take(kPath * 2);
        const u64 n = call("kernel32.dll", "GetModuleFileNameW", {0, buf, kPath});
        return n == 0 ? Str{} : read_wide(buf);
    }
    u32 last_error() override { return last_error_; }

    // -- standard handles and the console --------------------------------------
    Handle std_handle(int which) override {
        return handle(call("kernel32.dll", "GetStdHandle", {static_cast<u64>(0xFFFFFFF6u - static_cast<u32>(which))}));
    }
    void set_std_handle(int which, Handle h) override {
        (void)call("kernel32.dll", "SetStdHandle", {static_cast<u64>(0xFFFFFFF6u - static_cast<u32>(which)), raw(h)});
    }
    bool is_console(Handle h) override {
        if (h == 0 || h == kInvalidHandle) return false;
        Mark m(*this);
        const GuestAddr mode = take(4);
        return call("kernel32.dll", "GetConsoleMode", {raw(h), mode}) != 0;
    }
    u32 file_type(Handle h) override { return static_cast<u32>(call("kernel32.dll", "GetFileType", {raw(h)})); }
    u32 console_output_cp() override {
        const u32 cp = static_cast<u32>(call("kernel32.dll", "GetConsoleOutputCP", {}));
        return cp != 0 ? cp : static_cast<u32>(call("kernel32.dll", "GetOEMCP", {}));
    }
    u32 console_input_cp() override {
        const u32 cp = static_cast<u32>(call("kernel32.dll", "GetConsoleCP", {}));
        return cp != 0 ? cp : static_cast<u32>(call("kernel32.dll", "GetOEMCP", {}));
    }
    bool write_console(Handle h, const Str& text) override {
        usize at = 0;
        while (at < text.size()) {
            const usize n = std::min<usize>(text.size() - at, 8192);
            Mark m(*this);
            const GuestAddr buf = wide(text.substr(at, n));
            const GuestAddr written = take(4);
            if (call("kernel32.dll", "WriteConsoleW", {raw(h), buf, n, written, 0}) == 0) return fail();
            at += n;
        }
        return true;
    }
    std::optional<Str> read_console_line(Handle h) override {
        Mark m(*this);
        constexpr u32 kChars = 4096;
        const GuestAddr buf = take(kChars * 2);
        const GuestAddr got = take(4);
        if (call("kernel32.dll", "ReadConsoleW", {raw(h), buf, kChars, got, 0}) == 0) return std::nullopt;
        const u32 n = memory_.read_u32(got).value_or(0);
        if (n == 0) return std::nullopt;
        Str s;
        for (u32 i = 0; i < n; ++i) s.push_back(static_cast<char16_t>(memory_.read_u16(buf + i * 2).value_or(0)));
        // Ctrl+Z at the start of a line is the end of input.
        if (!s.empty() && s[0] == 0x1A) return std::nullopt;
        return s;
    }
    bool read_console_key(Handle h) override {
        Mark m(*this);
        const GuestAddr rec = take(20);  // INPUT_RECORD
        const GuestAddr got = take(4);
        for (;;) {
            if (call("kernel32.dll", "ReadConsoleInputW", {raw(h), rec, 1, got}) == 0) return false;
            if (memory_.read_u32(got).value_or(0) == 0) continue;
            const u16 type = memory_.read_u16(rec).value_or(0);
            if (type == 1 /* KEY_EVENT */ && memory_.read_u32(rec + 4).value_or(0) != 0) return true;
        }
    }
    void flush_console_input(Handle h) override { (void)call("kernel32.dll", "FlushConsoleInputBuffer", {raw(h)}); }
    std::optional<ConsoleInfo> console_info(Handle h) override {
        if (h == 0 || h == kInvalidHandle) return std::nullopt;
        Mark m(*this);
        const GuestAddr csbi = take(22);
        if (call("kernel32.dll", "GetConsoleScreenBufferInfo", {raw(h), csbi}) == 0) return std::nullopt;
        ConsoleInfo info;
        info.width = static_cast<i16>(memory_.read_u16(csbi).value_or(0));
        info.height = static_cast<i16>(memory_.read_u16(csbi + 2).value_or(0));
        info.cursor_x = static_cast<i16>(memory_.read_u16(csbi + 4).value_or(0));
        info.cursor_y = static_cast<i16>(memory_.read_u16(csbi + 6).value_or(0));
        info.attributes = memory_.read_u16(csbi + 8).value_or(7);
        info.window_top = static_cast<i16>(memory_.read_u16(csbi + 12).value_or(0));
        info.window_bottom = static_cast<i16>(memory_.read_u16(csbi + 16).value_or(0));
        return info;
    }
    bool clear_console(Handle h, u16 attributes) override {
        const auto info = console_info(h);
        if (!info) return false;
        Mark m(*this);
        const GuestAddr written = take(4);
        const u64 cells = static_cast<u64>(info->width) * static_cast<u64>(info->height);
        (void)call("kernel32.dll", "FillConsoleOutputCharacterW", {raw(h), u' ', cells, 0, written});
        (void)call("kernel32.dll", "FillConsoleOutputAttribute", {raw(h), attributes, cells, 0, written});
        return call("kernel32.dll", "SetConsoleCursorPosition", {raw(h), 0}) != 0;
    }
    bool set_console_colors(Handle h, u16 attributes) override {
        const auto info = console_info(h);
        if (!info) return false;
        Mark m(*this);
        const GuestAddr written = take(4);
        const u64 cells = static_cast<u64>(info->width) * static_cast<u64>(info->height);
        (void)call("kernel32.dll", "FillConsoleOutputAttribute", {raw(h), attributes, cells, 0, written});
        return call("kernel32.dll", "SetConsoleTextAttribute", {raw(h), attributes}) != 0;
    }
    bool set_console_title(const Str& title) override {
        Mark m(*this);
        return call("kernel32.dll", "SetConsoleTitleW", {wide(title)}) != 0 || fail();
    }
    Str console_title() override {
        Mark m(*this);
        const GuestAddr buf = take(kPath * 2);
        if (call("kernel32.dll", "GetConsoleTitleW", {buf, kPath}) == 0) return {};
        return read_wide(buf);
    }

    // -- handles and byte I/O ---------------------------------------------------
    Handle create_file(const Str& path, u32 access, u32 share, u32 disposition, u32 flags, bool inherit) override {
        Mark m(*this);
        const GuestAddr name = wide(path);
        const GuestAddr sa = inherit ? security_attributes() : 0;
        const u64 r = call("kernel32.dll", "CreateFileW", {name, access, share, sa, disposition, flags, 0});
        const Handle h = handle(r);
        if (h == kInvalidHandle || h == 0) {
            (void)fail();
            return kInvalidHandle;
        }
        return h;
    }
    bool read_file(Handle h, std::vector<u8>& buffer, u32 max, u32& got) override {
        got = 0;
        max = std::min<u32>(max, kArena / 2);
        Mark m(*this);
        const GuestAddr buf = take(max);
        const GuestAddr n = take(4);
        if (call("kernel32.dll", "ReadFile", {raw(h), buf, max, n, 0}) == 0) return fail();
        got = memory_.read_u32(n).value_or(0);
        buffer.resize(got);
        if (got != 0) (void)memory_.read_bytes(buf, reinterpret_cast<Byte*>(buffer.data()), got);
        return true;
    }
    bool write_file(Handle h, const u8* bytes, usize size) override {
        usize at = 0;
        while (at < size) {
            const usize n = std::min<usize>(size - at, kArena / 2);
            Mark m(*this);
            const GuestAddr buf = take(static_cast<u32>(n));
            const GuestAddr written = take(4);
            (void)memory_.write_bytes(buf, reinterpret_cast<const Byte*>(bytes + at), n);
            if (call("kernel32.dll", "WriteFile", {raw(h), buf, n, written, 0}) == 0) return fail();
            at += n;
        }
        return true;
    }
    bool seek_end(Handle h) override {
        Mark m(*this);
        const GuestAddr high = take(4);
        (void)memory_.write_u32(high, 0);
        return call("kernel32.dll", "SetFilePointer", {raw(h), 0, high, 2 /* FILE_END */}) != 0xFFFFFFFFull || fail();
    }
    bool seek(Handle h, u64 offset) override {
        Mark m(*this);
        const GuestAddr high = take(4);
        (void)memory_.write_u32(high, static_cast<u32>(offset >> 32));
        return call("kernel32.dll", "SetFilePointer", {raw(h), offset & 0xFFFFFFFFull, high, 0}) != 0xFFFFFFFFull || fail();
    }
    std::optional<u64> file_size(Handle h) override {
        Mark m(*this);
        const GuestAddr li = take(8);
        if (call("kernel32.dll", "GetFileSizeEx", {raw(h), li}) == 0) {
            (void)fail();
            return std::nullopt;
        }
        return memory_.read_u64(li).value_or(0);
    }
    void close_handle(Handle h) override {
        if (h != 0 && h != kInvalidHandle) (void)call("kernel32.dll", "CloseHandle", {raw(h)});
    }
    Handle duplicate_handle(Handle h, bool inherit) override {
        Mark m(*this);
        const GuestAddr out = take(8);
        const u64 self = is64_ ? ~0ull : 0xFFFFFFFFull;
        if (call("kernel32.dll", "DuplicateHandle", {self, raw(h), self, out, 0, inherit ? 1u : 0u, 2 /* SAME_ACCESS */}) == 0) {
            (void)fail();
            return kInvalidHandle;
        }
        return read_ptr(out);
    }
    bool create_pipe(Handle& r, Handle& w) override {
        Mark m(*this);
        const GuestAddr rp = take(8), wp = take(8);
        if (call("kernel32.dll", "CreatePipe", {rp, wp, security_attributes(), 0}) == 0) return fail();
        r = read_ptr(rp);
        w = read_ptr(wp);
        return true;
    }
    void set_inherit(Handle h, bool inherit) override {
        (void)call("kernel32.dll", "SetHandleInformation", {raw(h), 1 /* HANDLE_FLAG_INHERIT */, inherit ? 1u : 0u});
    }

    // -- code pages ----------------------------------------------------------------
    std::vector<u8> encode(u32 cp, const Str& text) override {
        std::vector<u8> out;
        usize at = 0;
        while (at < text.size()) {
            usize n = std::min<usize>(text.size() - at, 16384);
            // Keep a surrogate pair together.
            if (n < text.size() - at && text[at + n - 1] >= 0xD800 && text[at + n - 1] < 0xDC00) --n;
            Mark m(*this);
            const GuestAddr src = wide(text.substr(at, n));
            const u32 cap = static_cast<u32>(n * 4);
            const GuestAddr dst = take(cap);
            const u64 got = call("kernel32.dll", "WideCharToMultiByte", {cp, 0, src, n, dst, cap, 0, 0});
            const usize old = out.size();
            out.resize(old + got);
            if (got != 0) (void)memory_.read_bytes(dst, reinterpret_cast<Byte*>(out.data() + old), got);
            at += n;
        }
        return out;
    }
    Str decode(u32 cp, const u8* bytes, usize size) override {
        Str out;
        usize at = 0;
        while (at < size) {
            usize n = std::min<usize>(size - at, 32768);
            if (n < size - at && cp == 65001) {
                // Stop before a partial UTF-8 sequence.
                while (n > 0 && (bytes[at + n] & 0xC0) == 0x80) --n;
            }
            Mark m(*this);
            const GuestAddr src = take(static_cast<u32>(n));
            (void)memory_.write_bytes(src, reinterpret_cast<const Byte*>(bytes + at), n);
            const GuestAddr dst = take(static_cast<u32>(n * 2));
            const u64 got = call("kernel32.dll", "MultiByteToWideChar", {cp, 0, src, n, dst, n});
            for (u64 i = 0; i < got; ++i) out.push_back(static_cast<char16_t>(memory_.read_u16(dst + i * 2).value_or(0)));
            at += n;
        }
        return out;
    }

    // -- file system -----------------------------------------------------------------
    std::optional<std::vector<FindData>> find_files(const Str& pattern) override {
        Mark m(*this);
        const GuestAddr name = wide(pattern);
        const GuestAddr wfd = take(592);
        const Handle h = handle(call("kernel32.dll", "FindFirstFileW", {name, wfd}));
        if (h == kInvalidHandle || h == 0) {
            (void)fail();
            return std::nullopt;
        }
        std::vector<FindData> out;
        do {
            FindData f;
            f.attributes = memory_.read_u32(wfd).value_or(0);
            const auto ft = [&](u32 off) {
                return static_cast<u64>(memory_.read_u32(wfd + off).value_or(0)) |
                       (static_cast<u64>(memory_.read_u32(wfd + off + 4).value_or(0)) << 32);
            };
            f.creation = ft(4);
            f.last_access = ft(12);
            f.last_write = ft(20);
            f.size = (static_cast<u64>(memory_.read_u32(wfd + 28).value_or(0)) << 32) | memory_.read_u32(wfd + 32).value_or(0);
            f.name = read_wide(wfd + 44, 260);
            f.short_name = read_wide(wfd + 564, 14);
            out.push_back(std::move(f));
        } while (call("kernel32.dll", "FindNextFileW", {raw(h), wfd}) != 0);
        (void)call("kernel32.dll", "FindClose", {raw(h)});
        return out;
    }
    u32 file_attributes(const Str& path) override {
        Mark m(*this);
        const u32 a = static_cast<u32>(call("kernel32.dll", "GetFileAttributesW", {wide(path)}));
        if (a == 0xFFFFFFFFu) (void)fail();
        return a;
    }
    Str full_path(const Str& path) override { return path_call("GetFullPathNameW", path, true); }
    Str short_path(const Str& path) override { return path_call("GetShortPathNameW", path, false); }
    Str long_path(const Str& path) override { return path_call("GetLongPathNameW", path, false); }
    Str current_directory() override {
        Mark m(*this);
        const GuestAddr buf = take(kPath * 2);
        if (call("kernel32.dll", "GetCurrentDirectoryW", {kPath, buf}) == 0) return {};
        return read_wide(buf);
    }
    bool set_current_directory(const Str& path) override { return path_bool("SetCurrentDirectoryW", path); }
    bool create_directory(const Str& path) override {
        Mark m(*this);
        return call("kernel32.dll", "CreateDirectoryW", {wide(path), 0}) != 0 || fail();
    }
    bool remove_directory(const Str& path) override { return path_bool("RemoveDirectoryW", path); }
    bool delete_file(const Str& path) override { return path_bool("DeleteFileW", path); }
    bool move_file(const Str& from, const Str& to, u32 flags) override {
        Mark m(*this);
        return call("kernel32.dll", "MoveFileExW", {wide(from), wide(to), flags}) != 0 || fail();
    }
    bool copy_file(const Str& from, const Str& to) override {
        Mark m(*this);
        return call("kernel32.dll", "CopyFileW", {wide(from), wide(to), 0}) != 0 || fail();
    }
    bool set_file_attributes(const Str& path, u32 attributes) override {
        Mark m(*this);
        return call("kernel32.dll", "SetFileAttributesW", {wide(path), attributes}) != 0 || fail();
    }
    bool create_hard_link(const Str& link, const Str& target) override {
        Mark m(*this);
        return call("kernel32.dll", "CreateHardLinkW", {wide(link), wide(target), 0}) != 0 || fail();
    }
    bool create_symbolic_link(const Str& link, const Str& target, u32 flags) override {
        Mark m(*this);
        return (call("kernel32.dll", "CreateSymbolicLinkW", {wide(link), wide(target), flags}) & 0xFF) != 0 || fail();
    }
    bool set_junction(const Str& link, const Str& target) override {
        constexpr u64 GENERIC_WRITE = 0x40000000, OPEN_EXISTING = 3;
        constexpr u64 FLAGS = 0x02000000 /* BACKUP_SEMANTICS */ | 0x00200000 /* OPEN_REPARSE_POINT */;
        constexpr u64 FSCTL_SET_REPARSE_POINT = 0x000900A4;
        const Handle h = create_file(link, static_cast<u32>(GENERIC_WRITE), 0, static_cast<u32>(OPEN_EXISTING),
                                     static_cast<u32>(FLAGS), false);
        if (h == kInvalidHandle) return false;
        // REPARSE_DATA_BUFFER, IO_REPARSE_TAG_MOUNT_POINT: substitute name
        // "\??\<target>" then the print name, each NUL-terminated.
        const Str sub = u"\\??\\" + target;
        std::vector<u8> b;
        const auto put16 = [&](u16 v) { b.push_back(static_cast<u8>(v)); b.push_back(static_cast<u8>(v >> 8)); };
        const auto put32 = [&](u32 v) { put16(static_cast<u16>(v)); put16(static_cast<u16>(v >> 16)); };
        const u16 sub_bytes = static_cast<u16>(sub.size() * 2), print_bytes = static_cast<u16>(target.size() * 2);
        put32(0xA0000003u);
        put16(static_cast<u16>(8 + sub_bytes + 2 + print_bytes + 2));
        put16(0);
        put16(0);
        put16(sub_bytes);
        put16(static_cast<u16>(sub_bytes + 2));
        put16(print_bytes);
        for (const char16_t c : sub) put16(c);
        put16(0);
        for (const char16_t c : target) put16(c);
        put16(0);
        Mark m(*this);
        const GuestAddr buf = take(static_cast<u32>(b.size()));
        const GuestAddr ret = take(4);
        (void)memory_.write_bytes(buf, reinterpret_cast<const Byte*>(b.data()), b.size());
        const bool ok = call("kernel32.dll", "DeviceIoControl", {raw(h), FSCTL_SET_REPARSE_POINT, buf, b.size(), 0, 0, ret, 0}) != 0;
        if (!ok) (void)fail();
        const u32 saved = last_error_;
        close_handle(h);
        last_error_ = saved;
        return ok;
    }
    bool volume_information(const Str& root, Str& label, u32& serial) override {
        Mark m(*this);
        const GuestAddr lbl = take(261 * 2), ser = take(4), maxlen = take(4), flags = take(4), fs = take(261 * 2);
        if (call("kernel32.dll", "GetVolumeInformationW", {wide(root), lbl, 261, ser, maxlen, flags, fs, 261}) == 0) return fail();
        label = read_wide(lbl);
        serial = memory_.read_u32(ser).value_or(0);
        return true;
    }
    std::optional<u64> free_bytes(const Str& path) override {
        Mark m(*this);
        const GuestAddr a = take(8), t = take(8), f = take(8);
        if (call("kernel32.dll", "GetDiskFreeSpaceExW", {wide(path), a, t, f}) == 0) {
            (void)fail();
            return std::nullopt;
        }
        return memory_.read_u64(a).value_or(0);
    }
    u32 drive_type(const Str& root) override {
        Mark m(*this);
        return static_cast<u32>(call("kernel32.dll", "GetDriveTypeW", {wide(root)}));
    }

    // -- environment -------------------------------------------------------------------
    std::optional<Str> get_env(const Str& name) override {
        Mark m(*this);
        constexpr u32 kChars = 32768;
        const GuestAddr n = wide(name);
        const GuestAddr buf = take(kChars * 2);
        (void)call("kernel32.dll", "SetLastError", {0});
        const u64 len = call("kernel32.dll", "GetEnvironmentVariableW", {n, buf, kChars});
        if (len == 0) {
            const u32 e = static_cast<u32>(call("kernel32.dll", "GetLastError", {}));
            if (e == 203 /* ERROR_ENVVAR_NOT_FOUND */) return std::nullopt;
            return Str{};
        }
        if (len >= kChars) return std::nullopt;
        return read_wide(buf, static_cast<u32>(len));
    }
    bool set_env(const Str& name, const std::optional<Str>& value) override {
        Mark m(*this);
        const GuestAddr n = wide(name);
        const GuestAddr v = value ? wide(*value) : 0;
        return call("kernel32.dll", "SetEnvironmentVariableW", {n, v}) != 0 || fail();
    }
    std::vector<Str> environment() override {
        std::vector<Str> out;
        const GuestAddr block = static_cast<GuestAddr>(call("kernel32.dll", "GetEnvironmentStringsW", {}));
        if (block == 0) return out;
        GuestAddr at = block;
        for (usize guard = 0; guard < 65536; ++guard) {
            Str e = read_wide(at, 32768);
            if (e.empty()) break;
            at += (e.size() + 1) * 2;
            out.push_back(std::move(e));
        }
        (void)call("kernel32.dll", "FreeEnvironmentStringsW", {block});
        return out;
    }

    // -- processes ------------------------------------------------------------------------
    Handle create_process(const ProcessRequest& r, u32& process_id) override {
        const u32 si_size = is64_ ? 104 : 68;
        const u32 pi_size = is64_ ? 24 : 16;
        Mark m(*this);
        const GuestAddr si = take(si_size);
        const GuestAddr pi = take(pi_size);
        for (u32 i = 0; i < si_size; i += 4) (void)memory_.write_u32(si + i, 0);
        for (u32 i = 0; i < pi_size; i += 4) (void)memory_.write_u32(pi + i, 0);
        (void)memory_.write_u32(si, si_size);
        if (!r.title.empty()) write_ptr(si + (is64_ ? 24 : 12), wide(r.title));
        if (r.use_show_window) {
            (void)memory_.write_u32(si + (is64_ ? 60 : 44), 1 /* STARTF_USESHOWWINDOW */);
            (void)memory_.write_u16(si + (is64_ ? 64 : 48), r.show_window);
        }
        const GuestAddr app = r.application.empty() ? 0 : wide(r.application);
        const GuestAddr cmd = wide(r.command_line);  // CreateProcessW may write to it
        const GuestAddr dir = r.directory.empty() ? 0 : wide(r.directory);
        if (call("kernel32.dll", "CreateProcessW",
                 {app, cmd, 0, 0, r.inherit_handles ? 1u : 0u, r.creation_flags, 0, dir, si, pi}) == 0) {
            (void)fail();
            return 0;
        }
        const Handle process = read_ptr(pi);
        close_handle(read_ptr(pi + (is64_ ? 8 : 4)));
        process_id = memory_.read_u32(pi + (is64_ ? 16 : 8)).value_or(0);
        return process;
    }
    std::optional<Handle> shell_execute(const ShellRequest& r) override {
        const u32 size = is64_ ? 112 : 60;
        Mark m(*this);
        const GuestAddr sei = take(size);
        for (u32 i = 0; i < size; i += 4) (void)memory_.write_u32(sei + i, 0);
        (void)memory_.write_u32(sei, size);
        (void)memory_.write_u32(sei + 4, 0x40 /* NOCLOSEPROCESS */ | 0x400 /* FLAG_NO_UI */);
        const u32 p = is64_ ? 8 : 4;
        write_ptr(sei + (is64_ ? 24 : 16), wide(r.file));
        if (!r.parameters.empty()) write_ptr(sei + (is64_ ? 32 : 20), wide(r.parameters));
        if (!r.directory.empty()) write_ptr(sei + (is64_ ? 40 : 24), wide(r.directory));
        (void)memory_.write_u32(sei + (is64_ ? 48 : 28), static_cast<u32>(r.show));
        (void)p;
        if (call("shell32.dll", "ShellExecuteExW", {sei}) == 0) {
            (void)fail();
            return std::nullopt;
        }
        return read_ptr(sei + (is64_ ? 104 : 56));
    }
    void wait(Handle h) override { (void)call("kernel32.dll", "WaitForSingleObject", {raw(h), 0xFFFFFFFFull}); }
    u32 exit_code(Handle h) override {
        Mark m(*this);
        const GuestAddr code = take(4);
        if (call("kernel32.dll", "GetExitCodeProcess", {raw(h), code}) == 0) return 1;
        return memory_.read_u32(code).value_or(1);
    }
    u16 image_subsystem(const Str& path) override {
        constexpr u32 GENERIC_READ = 0x80000000u, OPEN_EXISTING = 3;
        const Handle f = create_file(path, GENERIC_READ, 1 | 2, OPEN_EXISTING, 0, false);
        if (f == kInvalidHandle) return 0;
        std::vector<u8> head;
        u32 got = 0;
        const bool ok = read_file(f, head, 4096, got);
        close_handle(f);
        if (!ok || got < 0x40 || head[0] != 'M' || head[1] != 'Z') return 0;
        const u32 nt = head[0x3C] | (head[0x3D] << 8) | (head[0x3E] << 16) | (static_cast<u32>(head[0x3F]) << 24);
        if (static_cast<u64>(nt) + 24 + 70 > got || head[nt] != 'P' || head[nt + 1] != 'E') return 0;
        const usize sub = nt + 24 + 68;
        return static_cast<u16>(head[sub] | (head[sub + 1] << 8));
    }

    // -- registry -----------------------------------------------------------------------------
    std::optional<Str> reg_query(u64 root, const Str& subkey, const Str& value, u32* type_out) override {
        Mark m(*this);
        const GuestAddr hk = take(8);
        if (call("advapi32.dll", "RegOpenKeyExW", {hkey(root), subkey.empty() ? 0 : wide(subkey), 0, 0x20019, hk}) != 0)
            return std::nullopt;
        const u64 key = read_ptr(hk);
        constexpr u32 kBytes = 65536;
        const GuestAddr type = take(4), data = take(kBytes), size = take(4);
        (void)memory_.write_u32(size, kBytes - 2);
        const u64 r = call("advapi32.dll", "RegQueryValueExW", {key, value.empty() ? 0 : wide(value), 0, type, data, size});
        (void)call("advapi32.dll", "RegCloseKey", {key});
        if (r != 0) return std::nullopt;
        const u32 t = memory_.read_u32(type).value_or(0);
        if (type_out) *type_out = t;
        const u32 n = memory_.read_u32(size).value_or(0);
        if (t == 4 /* REG_DWORD */) return winapi::sysprog::cmd::to_str(memory_.read_u32(data).value_or(0));
        if (t != 1 && t != 2) return std::nullopt;
        Str s = read_wide(data, n / 2);
        return s;
    }
    u32 reg_set_default(u64 root, const Str& subkey, const Str& value) override {
        Mark m(*this);
        const GuestAddr hk = take(8);
        const u64 r = call("advapi32.dll", "RegCreateKeyExW", {hkey(root), wide(subkey), 0, 0, 0, 0x20006, 0, hk, 0});
        if (r != 0) return static_cast<u32>(r);
        const u64 key = read_ptr(hk);
        const GuestAddr data = wide(value);
        const u64 s = call("advapi32.dll", "RegSetValueExW", {key, 0, 0, 1 /* REG_SZ */, data, (value.size() + 1) * 2});
        (void)call("advapi32.dll", "RegCloseKey", {key});
        return static_cast<u32>(s);
    }
    u32 reg_delete_key(u64 root, const Str& subkey) override {
        Mark m(*this);
        return static_cast<u32>(call("advapi32.dll", "RegDeleteKeyW", {hkey(root), wide(subkey)}));
    }
    std::vector<Str> reg_subkeys(u64 root, const Str& subkey) override {
        std::vector<Str> out;
        Mark m(*this);
        const GuestAddr hk = take(8);
        if (call("advapi32.dll", "RegOpenKeyExW", {hkey(root), subkey.empty() ? 0 : wide(subkey), 0, 0x20019, hk}) != 0)
            return out;
        const u64 key = read_ptr(hk);
        const GuestAddr name = take(512), len = take(4);
        for (u32 i = 0;; ++i) {
            (void)memory_.write_u32(len, 256);
            if (call("advapi32.dll", "RegEnumKeyExW", {key, i, name, len, 0, 0, 0, 0}) != 0) break;
            out.push_back(read_wide(name, memory_.read_u32(len).value_or(0)));
        }
        (void)call("advapi32.dll", "RegCloseKey", {key});
        return out;
    }

    // -- time and locale -----------------------------------------------------------------------
    SystemTime local_time() override {
        Mark m(*this);
        const GuestAddr st = take(16);
        (void)call("kernel32.dll", "GetLocalTime", {st});
        return read_systemtime(st);
    }
    bool set_local_time(const SystemTime& t) override {
        Mark m(*this);
        const GuestAddr st = take(16);
        const u16 f[8] = {t.year, t.month, t.day_of_week, t.day, t.hour, t.minute, t.second, t.milliseconds};
        for (u32 i = 0; i < 8; ++i) (void)memory_.write_u16(st + i * 2, f[i]);
        return call("kernel32.dll", "SetLocalTime", {st}) != 0 || fail();
    }
    SystemTime file_time_to_local(u64 file_time) override {
        Mark m(*this);
        const GuestAddr ft = take(8), lft = take(8), st = take(16);
        (void)memory_.write_u64(ft, file_time);
        (void)call("kernel32.dll", "FileTimeToLocalFileTime", {ft, lft});
        (void)call("kernel32.dll", "FileTimeToSystemTime", {lft, st});
        return read_systemtime(st);
    }
    Str locale_info(u32 type) override {
        Mark m(*this);
        const GuestAddr buf = take(256);
        if (call("kernel32.dll", "GetLocaleInfoW", {0x400, type, buf, 128}) == 0) return {};
        return read_wide(buf);
    }
    int compare_string(const Str& a, const Str& b, bool ignore_case) override {
        Mark m(*this);
        const u64 r = call("kernel32.dll", "CompareStringW", {0x400, ignore_case ? 1u : 0u, wide(a), 0xFFFFFFFFull, wide(b), 0xFFFFFFFFull});
        if (r == 0) return a < b ? -1 : a > b ? 1 : 0;
        return static_cast<int>(r) - 2;
    }
    Str system_message(u32 error) override {
        Mark m(*this);
        const GuestAddr buf = take(4096);
        const u64 n = call("kernel32.dll", "FormatMessageW", {0x1000 | 0x200, 0, error, 0, buf, 2048, 0});
        if (n == 0) return {};
        return read_wide(buf, static_cast<u32>(n));
    }
    void os_version(u32& major, u32& minor, u32& build) override {
        Mark m(*this);
        const GuestAddr info = take(284);
        (void)memory_.write_u32(info, 276);
        (void)call("ntdll.dll", "RtlGetVersion", {info});
        major = memory_.read_u32(info + 4).value_or(10);
        minor = memory_.read_u32(info + 8).value_or(0);
        build = memory_.read_u32(info + 12).value_or(0);
    }
    void sleep(u32 ms) override { (void)call("kernel32.dll", "Sleep", {ms}); }
    u64 tick_count() override { return call("kernel32.dll", "GetTickCount", {}); }

private:
    static constexpr u32 kArena = 0x100000;
    static constexpr u32 kPath = 32768;

    /// Returns the arena taken during one operation when it ends.
    class Mark {
    public:
        explicit Mark(GuestCmdHost& host) : host_(host), cursor_(host.cursor_) {}
        ~Mark() { host_.cursor_ = cursor_; }
        Mark(const Mark&) = delete;
        Mark& operator=(const Mark&) = delete;

    private:
        GuestCmdHost& host_;
        u32 cursor_;
    };

    GuestAddr take(u32 bytes) {
        const u32 aligned = (bytes + 15u) & ~15u;
        if (arena_ == 0 || cursor_ + aligned > kArena) return 0;
        const GuestAddr at = arena_ + cursor_;
        cursor_ += aligned;
        return at;
    }
    GuestAddr wide(const Str& text) {
        const GuestAddr at = take(static_cast<u32>((text.size() + 1) * 2));
        if (at == 0) return 0;
        std::vector<u8> b((text.size() + 1) * 2, 0);
        for (usize i = 0; i < text.size(); ++i) {
            b[i * 2] = static_cast<u8>(text[i]);
            b[i * 2 + 1] = static_cast<u8>(text[i] >> 8);
        }
        (void)memory_.write_bytes(at, reinterpret_cast<const Byte*>(b.data()), b.size());
        return at;
    }
    Str read_wide(GuestAddr at, u32 max = 32768) const {
        if (at == 0) return {};
        Str s;
        for (u32 i = 0; i < max; ++i) {
            const u16 c = memory_.read_u16(at + i * 2).value_or(0);
            if (c == 0) break;
            s.push_back(static_cast<char16_t>(c));
        }
        return s;
    }
    SystemTime read_systemtime(GuestAddr st) const {
        SystemTime t;
        u16* f[8] = {&t.year, &t.month, &t.day_of_week, &t.day, &t.hour, &t.minute, &t.second, &t.milliseconds};
        for (u32 i = 0; i < 8; ++i) *f[i] = memory_.read_u16(st + i * 2).value_or(0);
        return t;
    }
    [[nodiscard]] u64 read_ptr(GuestAddr at) const {
        return is64_ ? memory_.read_u64(at).value_or(0) : memory_.read_u32(at).value_or(0);
    }
    void write_ptr(GuestAddr at, u64 v) {
        if (is64_) (void)memory_.write_u64(at, v);
        else (void)memory_.write_u32(at, static_cast<u32>(v));
    }
    /// A guest HANDLE as cmd's host sees it (INVALID_HANDLE_VALUE of either
    /// width becomes kInvalidHandle).
    [[nodiscard]] Handle handle(u64 v) const {
        if (!is64_ && v == 0xFFFFFFFFull) return kInvalidHandle;
        return v;
    }
    [[nodiscard]] u64 raw(Handle h) const {
        if (h == kInvalidHandle) return is64_ ? ~0ull : 0xFFFFFFFFull;
        return h;
    }
    /// A predefined HKEY: (HKEY)(LONG)0x8000000n, sign-extended on x64.
    [[nodiscard]] u64 hkey(u64 root) const { return is64_ ? (0xFFFFFFFF00000000ull | (root & 0xFFFFFFFFull)) : root; }
    GuestAddr security_attributes() {
        const u32 size = is64_ ? 24 : 12;
        const GuestAddr sa = take(size);
        for (u32 i = 0; i < size; i += 4) (void)memory_.write_u32(sa + i, 0);
        (void)memory_.write_u32(sa, size);
        (void)memory_.write_u32(sa + (is64_ ? 16 : 8), 1);  // bInheritHandle
        return sa;
    }
    Str path_call(const char* fn, const Str& path, bool full) {
        Mark m(*this);
        const GuestAddr in = wide(path);
        const GuestAddr buf = take(kPath * 2);
        const u64 n = full ? call("kernel32.dll", fn, {in, kPath, buf, 0}) : call("kernel32.dll", fn, {in, buf, kPath});
        if (n == 0 || n >= kPath) {
            (void)fail();
            return {};
        }
        return read_wide(buf, static_cast<u32>(n));
    }
    bool path_bool(const char* fn, const Str& path) {
        Mark m(*this);
        return call("kernel32.dll", fn, {wide(path)}) != 0 || fail();
    }
    /// Record GetLastError; false.
    bool fail() {
        last_error_ = static_cast<u32>(call("kernel32.dll", "GetLastError", {}));
        return false;
    }
    u64 call(const char* dll, const char* name, std::vector<u64> args) {
        auto fn = ctx_.thunk_registry.get_thunk_address(dll, name);
        if (fn.is_err()) {
            static thread_local std::string reported;
            if (reported.find(name) == std::string::npos) {
                reported += name;
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED cmd.exe: guest export %s!%s is missing\n", dll, name);
            }
            last_error_ = 120;  // ERROR_CALL_NOT_IMPLEMENTED
            return 0;
        }
        const u64 r = ctx_.system_program_call(static_cast<GuestAddr>(fn.value()), args.data(), args.size(), is64_);
        return is64_ ? r : (r & 0xFFFFFFFFull);
    }

    RuntimeContext& ctx_;
    GuestMemory& memory_;
    bool is64_;
    GuestAddr arena_ = 0;
    u32 cursor_ = 0;
    u32 last_error_ = 0;
};

}  // namespace

u32 run_cmd_program(RuntimeContext& ctx, GuestMemory& memory, bool is_64bit) {
    GuestCmdHost host(ctx, memory, is_64bit);
    if (!host.usable()) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED cmd.exe: no guest call bridge in this process\n");
        return 1;
    }
    return winapi::sysprog::cmd::run_cmd(host);
}

}  // namespace vitreo::cli
