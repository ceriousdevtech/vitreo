// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// DLL registry part: the script engine's guest side. vbscript.dll's exports
// (the IDispatchEx / IEnumVARIANT thunks of engine objects handed to the
// guest), this process's COM port for the engine (guest calls through the
// thunk registry), the process script host (CreateObject through the guest's
// ole32), and cscript.exe / wscript.exe (winapi/script/wsh).

#include "dll_registry_internal.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/guest_text.hpp"
#include "winapi/script/scrrun/scrrun.hpp"
#include "winapi/script/vbscript/vbs_activescript.hpp"
#include "winapi/script/vbscript/vbs_com.hpp"
#include "winapi/script/wsh/wsh_host.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <cstring>
#include <memory>
#include <mutex>

namespace vitreo::cli {

namespace {

/// The engine's view of this guest process: guest calls of Vitreo's own
/// exports, from whichever guest thread the script runs on.
class AppComPort final : public winapi::vbscript::GuestComPort {
public:
    AppComPort(RuntimeContext& ctx, GuestMemory& memory, bool is64) : ctx_(ctx), memory_(memory), is64_(is64) {}
    GuestMemory& memory() override { return memory_; }
    [[nodiscard]] bool is_64bit() const override { return is64_; }
    u64 call(GuestAddr fn, const std::vector<u64>& args) override {
        if (!ctx_.system_program_call || fn == 0) return 0x8000FFFFu;  // E_UNEXPECTED
        std::vector<u64> a = args;
        const u64 r = ctx_.system_program_call(fn, a.data(), a.size(), is64_);
        return is64_ ? r : (r & 0xFFFFFFFFull);
    }
    GuestAddr export_address(std::string_view dll, std::string_view name) override {
        auto fn = ctx_.thunk_registry.get_thunk_address(dll, name, true);
        return fn.is_ok() ? static_cast<GuestAddr>(fn.value()) : 0;
    }

private:
    RuntimeContext& ctx_;
    GuestMemory& memory_;
    bool is64_;
};

std::unique_ptr<AppComPort> g_port;
/// scrrun's file system operations: kernel32 / shell32 / version calls of
/// this process, from the calling guest thread.
class GuestFsPort final : public winapi::scrrun::FsPort {
public:
    GuestFsPort(RuntimeContext& ctx, GuestMemory& memory, bool is64) : ctx_(ctx), memory_(memory), is64_(is64) {}

    u32 last_error() override { return last_error_; }
    std::optional<u32> attributes(const std::u16string& path) override {
        Buf p(*this, path);
        const u32 a = static_cast<u32>(k32("GetFileAttributesW", {p.at}));
        if (a == 0xFFFFFFFFu) {
            note();
            return std::nullopt;
        }
        return a;
    }
    bool set_attributes(const std::u16string& path, u32 attrs) override {
        Buf p(*this, path);
        return ok(k32("SetFileAttributesW", {p.at, attrs}));
    }
    std::optional<Entry> stat(const std::u16string& path) override {
        auto v = find(path, true);
        if (v.empty()) return std::nullopt;
        return v.front();
    }
    std::vector<Entry> list(const std::u16string& dir) override {
        std::u16string pattern = dir;
        if (!pattern.empty() && pattern.back() != u'\\' && pattern.back() != u'/') pattern += u"\\";
        return find(pattern + u"*", false);
    }
    bool create_directory(const std::u16string& path) override {
        Buf p(*this, path);
        return ok(k32("CreateDirectoryW", {p.at, 0}));
    }
    bool remove_directory(const std::u16string& path) override {
        Buf p(*this, path);
        return ok(k32("RemoveDirectoryW", {p.at}));
    }
    bool delete_file(const std::u16string& path) override {
        Buf p(*this, path);
        return ok(k32("DeleteFileW", {p.at}));
    }
    bool copy_file(const std::u16string& from, const std::u16string& to, bool fail_if_exists) override {
        Buf a(*this, from), b(*this, to);
        return ok(k32("CopyFileW", {a.at, b.at, fail_if_exists ? 1u : 0u}));
    }
    bool move_file(const std::u16string& from, const std::u16string& to) override {
        Buf a(*this, from), b(*this, to);
        return ok(k32("MoveFileW", {a.at, b.at}));
    }
    std::u16string full_path(const std::u16string& path) override {
        Buf p(*this, path);
        Buf out(*this, 2048);
        const u64 n = k32("GetFullPathNameW", {p.at, 1024, out.at, 0});
        return n == 0 || n > 1024 ? path : read(out.at);
    }
    std::u16string short_path(const std::u16string& path) override {
        Buf p(*this, path);
        Buf out(*this, 2048);
        const u64 n = k32("GetShortPathNameW", {p.at, out.at, 1024});
        return n == 0 || n > 1024 ? path : read(out.at);
    }
    u64 open(const std::u16string& path, u32 access, u32 share, u32 disposition) override {
        Buf p(*this, path);
        const u64 h = k32("CreateFileW", {p.at, access, share, 0, disposition, 0x80, 0});
        if (h == invalid()) {
            note();
            return 0;
        }
        return h;
    }
    std::optional<std::vector<u8>> read(u64 handle, u32 max) override {
        Buf buf(*this, max), got(*this, 8);
        if (!ok(k32("ReadFile", {handle, buf.at, max, got.at, 0}))) return std::nullopt;
        const u32 n = memory_.read_u32(got.at).value_or(0);
        std::vector<u8> out(n);
        if (n != 0) (void)memory_.read_bytes(buf.at, reinterpret_cast<Byte*>(out.data()), n);
        return out;
    }
    bool write(u64 handle, const std::vector<u8>& bytes) override {
        Buf buf(*this, static_cast<u32>(bytes.size())), got(*this, 8);
        (void)memory_.write_bytes(buf.at, reinterpret_cast<const Byte*>(bytes.data()), bytes.size());
        return ok(k32("WriteFile", {handle, buf.at, bytes.size(), got.at, 0}));
    }
    bool seek_end(u64 handle) override { return k32("SetFilePointer", {handle, 0, 0, 2 /* FILE_END */}) != 0xFFFFFFFFu; }
    void close(u64 handle) override { (void)k32("CloseHandle", {handle}); }
    u64 std_handle(int which) override {
        const u64 h = k32("GetStdHandle", {static_cast<u64>(0xFFFFFFF6u - static_cast<u32>(which))});
        return h == invalid() ? 0 : h;
    }
    std::u16string windows_directory() override { return dir_call("GetWindowsDirectoryW"); }
    std::u16string system_directory() override { return dir_call("GetSystemDirectoryW"); }
    std::u16string temp_directory() override {
        Buf out(*this, 2048);
        const u64 n = k32("GetTempPathW", {1024, out.at});
        return n == 0 ? std::u16string() : read(out.at);
    }
    std::vector<std::u16string> logical_drives() override {
        Buf out(*this, 1024);
        const u64 n = k32("GetLogicalDriveStringsW", {511, out.at});
        std::vector<std::u16string> drives;
        std::u16string cur;
        for (u64 i = 0; i < n; ++i) {
            const u16 c = memory_.read_u16(out.at + static_cast<GuestAddr>(i * 2)).value_or(0);
            if (c == 0) {
                if (!cur.empty()) drives.push_back(cur);
                cur.clear();
            } else {
                cur.push_back(static_cast<char16_t>(c));
            }
        }
        return drives;
    }
    u32 drive_type(const std::u16string& root) override {
        Buf p(*this, root);
        return static_cast<u32>(k32("GetDriveTypeW", {p.at}));
    }
    bool volume(const std::u16string& root, std::u16string& name, u32& serial, std::u16string& file_system) override {
        Buf p(*this, root), n(*this, 600), s(*this, 8), fs(*this, 600);
        if (!ok(k32("GetVolumeInformationW", {p.at, n.at, 261, s.at, 0, 0, fs.at, 261}))) return false;
        name = read(n.at);
        serial = memory_.read_u32(s.at).value_or(0);
        file_system = read(fs.at);
        return true;
    }
    bool set_volume_label(const std::u16string& root, const std::u16string& label) override {
        Buf p(*this, root), l(*this, label);
        return ok(k32("SetVolumeLabelW", {p.at, l.at}));
    }
    bool free_space(const std::u16string& root, u64& available, u64& total, u64& free) override {
        Buf p(*this, root), a(*this, 8), t(*this, 8), f(*this, 8);
        if (!ok(k32("GetDiskFreeSpaceExW", {p.at, a.at, t.at, f.at}))) return false;
        available = memory_.read_u64(a.at).value_or(0);
        total = memory_.read_u64(t.at).value_or(0);
        free = memory_.read_u64(f.at).value_or(0);
        return true;
    }
    std::u16string file_version(const std::u16string& path) override {
        Buf p(*this, path), h(*this, 8);
        const u32 size = static_cast<u32>(call("version.dll", "GetFileVersionInfoSizeW", {p.at, h.at}));
        if (size == 0) return {};
        Buf data(*this, size), pv(*this, 8), plen(*this, 8), sub(*this, std::u16string(u"\\"));
        if (call("version.dll", "GetFileVersionInfoW", {p.at, 0, size, data.at}) == 0) return {};
        if (call("version.dll", "VerQueryValueW", {data.at, sub.at, pv.at, plen.at}) == 0) return {};
        const GuestAddr ffi = static_cast<GuestAddr>(is64_ ? memory_.read_u64(pv.at).value_or(0) : memory_.read_u32(pv.at).value_or(0));
        // VS_FIXEDFILEINFO: dwFileVersionMS at 8, dwFileVersionLS at 12.
        const u32 ms = memory_.read_u32(ffi + 8).value_or(0), ls = memory_.read_u32(ffi + 12).value_or(0);
        return winapi::vbscript::to_u16(std::to_string(ms >> 16) + "." + std::to_string(ms & 0xFFFF) + "." + std::to_string(ls >> 16) + "." +
                      std::to_string(ls & 0xFFFF));
    }
    std::u16string type_name(const std::u16string& path, u32 attributes) override {
        // SHGetFileInfoW(path, attrs, &sfi, sizeof sfi, SHGFI_TYPENAME |
        // SHGFI_USEFILEATTRIBUTES); SHFILEINFOW: szTypeName after
        // hIcon, iIcon, dwAttributes and szDisplayName[260].
        const u32 size = is64_ ? 696 : 692;
        Buf p(*this, path), sfi(*this, size);
        if (call("shell32.dll", "SHGetFileInfoW", {p.at, attributes, sfi.at, size, 0x400 | 0x10}) == 0) return {};
        const u32 off = (is64_ ? 16 : 12) + 520;
        return read(sfi.at + off);
    }
    double local_date(u64 filetime) override {
        Buf ft(*this, 8), lft(*this, 8), st(*this, 16), d(*this, 8);
        (void)memory_.write_u64(ft.at, filetime);
        if (k32("FileTimeToLocalFileTime", {ft.at, lft.at}) == 0 || k32("FileTimeToSystemTime", {lft.at, st.at}) == 0) return 0;
        if (call("oleaut32.dll", "SystemTimeToVariantTime", {st.at, d.at}) == 0) return 0;
        const u64 bits = memory_.read_u64(d.at).value_or(0);
        double r;
        std::memcpy(&r, &bits, 8);
        return r;
    }

private:
    /// A HeapAlloc'd guest buffer freed at scope end.
    struct Buf {
        GuestFsPort& o;
        GuestAddr at{0};
        Buf(GuestFsPort& owner, u32 bytes) : o(owner) { at = o.alloc(std::max<u32>(bytes, 8)); }
        Buf(GuestFsPort& owner, const std::u16string& s) : o(owner) {
            at = o.alloc(static_cast<u32>((s.size() + 1) * 2));
            for (usize i = 0; at != 0 && i < s.size(); ++i) (void)o.memory_.write_u16(at + static_cast<GuestAddr>(i * 2), static_cast<u16>(s[i]));
        }
        ~Buf() { o.release(at); }
        Buf(const Buf&) = delete;
        Buf& operator=(const Buf&) = delete;
    };
    u64 call(const char* dll, const char* name, std::vector<u64> args) {
        auto fn = ctx_.thunk_registry.get_thunk_address(dll, name);
        if (fn.is_err() || !ctx_.system_program_call) return 0;
        const u64 r = ctx_.system_program_call(static_cast<GuestAddr>(fn.value()), args.data(), args.size(), is64_);
        return is64_ ? r : (r & 0xFFFFFFFFull);
    }
    u64 k32(const char* name, std::vector<u64> args) { return call("kernel32.dll", name, std::move(args)); }
    [[nodiscard]] u64 invalid() const { return is64_ ? ~0ull : 0xFFFFFFFFull; }
    void note() { last_error_ = static_cast<u32>(k32("GetLastError", {})); }
    bool ok(u64 r) {
        if (r == 0) note();
        return r != 0;
    }
    GuestAddr alloc(u32 bytes) {
        const u64 heap = k32("GetProcessHeap", {});
        return static_cast<GuestAddr>(k32("HeapAlloc", {heap, 0x8, bytes}));
    }
    void release(GuestAddr p) {
        if (p != 0) (void)k32("HeapFree", {k32("GetProcessHeap", {}), 0, p});
    }
    std::u16string read(GuestAddr at) const {
        return winapi::guest_text::read_u16z(memory_, at, 32768, winapi::guest_text::OnFault::Truncate,
                                            winapi::guest_text::OnCap::Truncate)
            .value_or(u"");
    }
    std::u16string dir_call(const char* name) {
        Buf out(*this, 2048);
        const u64 n = k32(name, {out.at, 1024});
        return n == 0 ? std::u16string() : read(out.at);
    }
    std::vector<Entry> find(const std::u16string& pattern, bool single) {
        // WIN32_FIND_DATAW: dwFileAttributes 0, ftCreationTime 4,
        // ftLastAccessTime 12, ftLastWriteTime 20, nFileSizeHigh 28,
        // nFileSizeLow 32, reserved 36/40, cFileName 44 (260), then
        // cAlternateFileName (14).
        std::vector<Entry> out;
        Buf p(*this, pattern), data(*this, 600);
        const u64 h = k32("FindFirstFileW", {p.at, data.at});
        if (h == invalid()) {
            note();
            return out;
        }
        do {
            Entry e;
            e.attributes = memory_.read_u32(data.at).value_or(0);
            e.created = memory_.read_u64(data.at + 4).value_or(0);
            e.accessed = memory_.read_u64(data.at + 12).value_or(0);
            e.written = memory_.read_u64(data.at + 20).value_or(0);
            e.size = (static_cast<u64>(memory_.read_u32(data.at + 28).value_or(0)) << 32) | memory_.read_u32(data.at + 32).value_or(0);
            e.name = read(data.at + 44);
            e.short_name = read(data.at + 44 + 520);
            if (single) {
                out.push_back(std::move(e));
                break;
            }
            if (e.name != u"." && e.name != u"..") out.push_back(std::move(e));
        } while (k32("FindNextFileW", {h, data.at}) != 0);
        (void)k32("FindClose", {h});
        return out;
    }

    RuntimeContext& ctx_;
    GuestMemory& memory_;
    bool is64_;
    u32 last_error_{0};
};

std::unique_ptr<GuestFsPort> g_fs;

std::unique_ptr<winapi::vbscript::GuestEngineHost> g_script_host;

[[nodiscard]] std::u16string to_u16(std::string_view utf8) { return winapi::vbscript::to_u16(utf8); }

/// cscript / wscript's process operations, each a call of the guest-visible
/// kernel32 / user32 export it names.
class GuestWshHost final : public winapi::wsh::WshHost {
public:
    GuestWshHost(RuntimeContext& ctx, GuestMemory& memory, bool is64) : ctx_(ctx), memory_(memory), is64_(is64) {}

    void write_stdout(std::u16string_view text) override { write_handle(0xFFFFFFF5u, text); }  // STD_OUTPUT_HANDLE
    void write_stderr(std::u16string_view text) override { write_handle(0xFFFFFFF4u, text); }  // STD_ERROR_HANDLE
    std::optional<std::u16string> read_stdin_line() override {
        std::string line;
        for (;;) {
            if (pending_.empty() && !fill()) {
                if (line.empty() && eof_) return std::nullopt;
                break;
            }
            const char c = pending_.front();
            pending_.erase(pending_.begin());
            if (c == '\n') break;
            if (c != '\r') line.push_back(c);
        }
        return decode(line);
    }
    bool stdin_at_end() override { return pending_.empty() && !fill(); }
    std::optional<std::vector<u8>> read_file(const std::u16string& path) override {
        constexpr u64 GENERIC_READ = 0x80000000, FILE_SHARE_READ = 1, OPEN_EXISTING = 3;
        const GuestAddr p = wide(path);
        const u64 f = call("kernel32.dll", "CreateFileW", {p, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0});
        free(p);
        if (f == invalid()) return std::nullopt;
        std::vector<u8> out;
        const GuestAddr buf = alloc(0x10000);
        const GuestAddr got = alloc(8);
        for (;;) {
            if (call("kernel32.dll", "ReadFile", {f, buf, 0x10000, got, 0}) == 0) break;
            const u32 n = memory_.read_u32(got).value_or(0);
            if (n == 0) break;
            std::vector<Byte> chunk(n);
            (void)memory_.read_bytes(buf, chunk.data(), n);
            out.insert(out.end(), chunk.begin(), chunk.end());
        }
        free(buf);
        free(got);
        (void)call("kernel32.dll", "CloseHandle", {f});
        return out;
    }
    std::u16string full_path(const std::u16string& path) override {
        const GuestAddr p = wide(path);
        const GuestAddr buf = alloc(2 * 1024);
        const u64 n = call("kernel32.dll", "GetFullPathNameW", {p, 1024, buf, 0});
        std::u16string r = n == 0 ? path : read_wide(buf);
        free(p);
        free(buf);
        return r;
    }
    std::u16string system_message(winapi::vbscript::HRESULT h) override {
        constexpr u64 FORMAT_MESSAGE_FROM_SYSTEM = 0x1000, FORMAT_MESSAGE_IGNORE_INSERTS = 0x200;
        const GuestAddr buf = alloc(2 * 2048);
        const u64 n = call("kernel32.dll", "FormatMessageW",
                           {FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, 0, static_cast<u32>(h), 0, buf, 2048, 0});
        std::u16string r = n == 0 ? std::u16string() : read_wide(buf);
        free(buf);
        return r;
    }
    std::u16string executable_path() override {
        const GuestAddr buf = alloc(2 * 1024);
        const u64 n = call("kernel32.dll", "GetModuleFileNameW", {0, buf, 1024});
        std::u16string r = n == 0 ? std::u16string() : read_wide(buf);
        free(buf);
        return r;
    }
    void sleep(u32 ms) override { (void)call("kernel32.dll", "Sleep", {ms}); }
    winapi::vbscript::EngineHost& engine_host() override { return *g_script_host; }
    void message_window(const std::u16string& text, const std::u16string& title) override {
        const GuestAddr t = wide(text), c = wide(title);
        (void)call("user32.dll", "MessageBoxW", {0, t, c, 0});
        free(t);
        free(c);
    }

private:
    u64 call(const char* dll, const char* name, std::vector<u64> args) {
        auto fn = ctx_.thunk_registry.get_thunk_address(dll, name);
        if (fn.is_err() || !ctx_.system_program_call) return 0;
        const u64 r = ctx_.system_program_call(static_cast<GuestAddr>(fn.value()), args.data(), args.size(), is64_);
        return is64_ ? r : (r & 0xFFFFFFFFull);
    }
    [[nodiscard]] u64 invalid() const { return is64_ ? ~0ull : 0xFFFFFFFFull; }
    GuestAddr alloc(u32 bytes) {
        // HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes).
        const u64 heap = call("kernel32.dll", "GetProcessHeap", {});
        return static_cast<GuestAddr>(call("kernel32.dll", "HeapAlloc", {heap, 0x8, bytes}));
    }
    void free(GuestAddr p) {
        if (p != 0) (void)call("kernel32.dll", "HeapFree", {call("kernel32.dll", "GetProcessHeap", {}), 0, p});
    }
    GuestAddr wide(std::u16string_view s) {
        const GuestAddr p = alloc(static_cast<u32>((s.size() + 1) * 2));
        for (usize i = 0; p != 0 && i < s.size(); ++i) (void)memory_.write_u16(p + i * 2, static_cast<u16>(s[i]));
        return p;
    }
    std::u16string read_wide(GuestAddr at) const {
        return winapi::guest_text::read_u16z(memory_, at, 32768, winapi::guest_text::OnFault::Truncate,
                                            winapi::guest_text::OnCap::Truncate)
            .value_or(u"");
    }
    /// The console's output code page, or the OEM code page when the
    /// handle is not a console (cscript: WideCharToMultiByte(CP_OEMCP)).
    void write_handle(u32 which, std::u16string_view text) {
        const u64 h = call("kernel32.dll", "GetStdHandle", {which});
        if (h == 0 || h == invalid()) return;
        const GuestAddr mode = alloc(8);
        const bool console = call("kernel32.dll", "GetConsoleMode", {h, mode}) != 0;
        free(mode);
        if (console) {
            const GuestAddr t = wide(text);
            const GuestAddr n = alloc(8);
            (void)call("kernel32.dll", "WriteConsoleW", {h, t, text.size(), n, 0});
            free(t);
            free(n);
            return;
        }
        std::vector<u8> bytes(text.size() * 2 + 4);
        const u8 def = '?';
        auto r = winapi::codepage::wide_to_multi_byte(winapi::codepage::kOemCodePage, 0,
                                                      reinterpret_cast<const u16*>(text.data()), text.size(),
                                                      bytes.data(), bytes.size(), &def, false);
        bytes.resize(r.count);
        if (bytes.empty()) return;
        const GuestAddr data = alloc(static_cast<u32>(bytes.size()));
        const GuestAddr n = alloc(8);
        (void)memory_.write_bytes(data, reinterpret_cast<const Byte*>(bytes.data()), bytes.size());
        (void)call("kernel32.dll", "WriteFile", {h, data, bytes.size(), n, 0});
        free(data);
        free(n);
    }
    bool fill() {
        if (eof_) return false;
        const u64 h = call("kernel32.dll", "GetStdHandle", {0xFFFFFFF6u});  // STD_INPUT_HANDLE
        if (h == 0 || h == invalid()) {
            eof_ = true;
            return false;
        }
        const GuestAddr buf = alloc(4096);
        const GuestAddr got = alloc(8);
        const bool ok = call("kernel32.dll", "ReadFile", {h, buf, 4096, got, 0}) != 0;
        const u32 n = memory_.read_u32(got).value_or(0);
        if (ok && n != 0) {
            std::vector<Byte> chunk(n);
            (void)memory_.read_bytes(buf, chunk.data(), n);
            pending_.insert(pending_.end(), chunk.begin(), chunk.end());
        } else {
            eof_ = true;
        }
        free(buf);
        free(got);
        return !pending_.empty();
    }
    std::u16string decode(const std::string& bytes) {
        std::u16string out(bytes.size() + 1, u'\0');
        auto r = winapi::codepage::multi_byte_to_wide(winapi::codepage::kOemCodePage, 0,
                                                      reinterpret_cast<const u8*>(bytes.data()), bytes.size(),
                                                      reinterpret_cast<u16*>(out.data()), out.size());
        out.resize(r.count);
        return out;
    }

    RuntimeContext& ctx_;
    GuestMemory& memory_;
    bool is64_;
    std::vector<char> pending_;
    bool eof_{false};
};

}  // namespace

void install_script_port(RuntimeContext& ctx, GuestMemory& memory, bool is_64bit) {
    g_port = std::make_unique<AppComPort>(ctx, memory, is_64bit);
    winapi::vbscript::set_guest_com_port(g_port.get());
    g_script_host = std::make_unique<winapi::vbscript::GuestEngineHost>(*g_port);
    g_fs = std::make_unique<GuestFsPort>(ctx, memory, is_64bit);
}

winapi::vbscript::EngineHost* process_script_host() { return g_script_host.get(); }

void register_script_dlls(RuntimeContext& ctx) {
    auto& reg = ctx.thunk_registry;
    // vbscript.dll: the engine objects' guest interfaces.
    winapi::DllExports vbscript;
    for (const auto* list : {&winapi::vbscript::com_thunk_exports(), &winapi::vbscript::active_script_thunk_exports()}) {
        for (const winapi::vbscript::ThunkExport& t : *list) {
            auto fn = t.fn;
            vbscript.entries.push_back(winapi::ExportEntry{t.name, 0, [fn](winapi::Marshaler& m) { m.set_return(fn(m)); },
                                                           t.stack_bytes});
        }
    }
    // CLSID_VBScriptRegExp (the VBScript.RegExp ProgID, measured HKCR).
    constexpr Guid kClsidRegExp{0x3F4DACA4, 0x160D, 0x11D2, {0xA8, 0xE9, 0x00, 0x10, 0x4B, 0x36, 0x5C, 0x9F}};
    const auto server_exports = [](winapi::DllExports& dll,
                                   std::function<std::vector<std::pair<Guid, std::function<winapi::vbscript::ObjectRef()>>>()> classes) {
        dll.entries.push_back(winapi::ExportEntry{"DllGetClassObject", 0, [classes](winapi::Marshaler& m) {
            auto* port = winapi::vbscript::guest_com_port();
            if (port == nullptr) {
                m.set_return(0x8000FFFFu);
                return;
            }
            // CLSID_VBScript: the Active Scripting engine object.
            const auto clsid = m.read_struct<Guid>(m.arg_ptr(0));
            const auto iid = m.read_struct<Guid>(m.arg_ptr(1));
            if (clsid.is_ok() && clsid.value() == winapi::vbscript::kClsidVBScript && classes().size() == 1) {
                if (m.arg_ptr(2) == 0) {
                    m.set_return(0x80004003u);
                    return;
                }
                (void)m.write_ptr(m.arg_ptr(2), 0);
                if (iid.is_err() || !(iid.value() == winapi::vbscript::kIidIClassFactory ||
                                      iid.value() == Guid{0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}})) {
                    m.set_return(0x80004002u);
                    return;
                }
                const GuestAddr f = winapi::vbscript::active_script_class_factory(*port);
                if (f == 0) {
                    m.set_return(0x8007000Eu);
                    return;
                }
                (void)m.write_ptr(m.arg_ptr(2), f);
                m.set_return(0u);
                return;
            }
            m.set_return(static_cast<u32>(winapi::vbscript::get_class_object(*port, m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2), classes())));
        }, 12});
        // The classes are part of the system: the server stays loaded.
        dll.entries.push_back(winapi::ExportEntry{"DllCanUnloadNow", 0, [](winapi::Marshaler& m) { m.set_return(1u); }, 0});
        // Registration is built in (capsule registry seed_script_classes).
        dll.entries.push_back(winapi::ExportEntry{"DllRegisterServer", 0, [](winapi::Marshaler& m) { m.set_return(0u); }, 0});
        dll.entries.push_back(winapi::ExportEntry{"DllUnregisterServer", 0, [](winapi::Marshaler& m) { m.set_return(0u); }, 0});
    };
    server_exports(vbscript, [kClsidRegExp] {
        return std::vector<std::pair<Guid, std::function<winapi::vbscript::ObjectRef()>>>{
            {kClsidRegExp, [] { return winapi::vbscript::make_regexp(); }}};
    });
    (void)reg.register_dll("vbscript.dll", std::move(vbscript));

    // scrrun.dll: the Microsoft Scripting Runtime.
    winapi::DllExports scrrun;
    server_exports(scrrun, [] {
        return std::vector<std::pair<Guid, std::function<winapi::vbscript::ObjectRef()>>>{
            {winapi::scrrun::kClsidDictionary, [] { return winapi::scrrun::make_dictionary(); }},
            {winapi::scrrun::kClsidFileSystemObject, []() -> winapi::vbscript::ObjectRef {
                 return g_fs ? winapi::scrrun::make_file_system_object(*g_fs) : nullptr;
             }}};
    });
    (void)reg.register_dll("scrrun.dll", std::move(scrrun));
}

u32 run_wsh_program(RuntimeContext& ctx, GuestMemory& memory, bool is_64bit, bool windowed) {
    if (!g_script_host) return 1;
    GuestWshHost host(ctx, memory, is_64bit);
    std::vector<std::u16string> argv;
    const std::u16string command_line = to_u16(ctx.env_mgr.get_command_line_w_utf8());
    ctx.shell_mgr.command_line_to_argv(command_line, to_u16(ctx.module_mgr.main_module_path()), argv);
    if (!argv.empty()) argv.erase(argv.begin());
    return winapi::wsh::run_script_host(host, argv, windowed);
}

}  // namespace vitreo::cli
