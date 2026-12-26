// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// mscoree.dll registry parts used by dll_registry_mscoree.cpp (the OS shim and
// the .NET Framework 2.0-3.5 Mono route).
#pragma once

#include "dll_registry_internal.hpp"
#include "winapi/core/guest_text.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/system/mscoree/mscoree_shim.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vitreo::cli::mscoree_detail {

/// The shim's guest operations: calls of the kernel32 exports the in-box
/// mscoree.dll imports, made on the calling guest thread. One scratch page
/// per operation, taken lazily: a bound shim's forwards make no calls.
class GuestShimHost final : public winapi::mscoree::ShimHost {
public:
    GuestShimHost(RuntimeContext& ctx, GuestMemory& memory, bool is64) : ctx_(ctx), memory_(memory), is64_(is64) {}
    ~GuestShimHost() override {
        if (scratch_ != 0) (void)ctx_.vmm.virtual_free_internal(scratch_);
    }
    GuestShimHost(const GuestShimHost&) = delete;
    GuestShimHost& operator=(const GuestShimHost&) = delete;

    [[nodiscard]] bool is_64bit() const override { return is64_; }

    std::optional<std::u16string> environment_variable(std::u16string_view name) override {
        constexpr u32 kChars = 2048;
        Mark mark(*this);
        const GuestAddr n = wide(std::u16string(name));
        const GuestAddr buf = take(kChars * 2);
        if (n == 0 || buf == 0) return std::nullopt;
        const u64 len = call("kernel32.dll", "GetEnvironmentVariableW", {n, buf, kChars}) & 0xFFFFFFFFu;
        if (len == 0) return std::nullopt;
        if (len < kChars) return read_wide(buf);
        // Longer than the scratch buffer (PATH often is): len is the size
        // needed, with the NUL.
        const u32 bytes = static_cast<u32>(((len * 2) + 0xFFF) & ~u64{0xFFF});
        const GuestAddr big = static_cast<GuestAddr>(ctx_.vmm.virtual_alloc(0, bytes, 0x3000, 0x04));
        if (big == 0) return std::nullopt;
        const u64 got = call("kernel32.dll", "GetEnvironmentVariableW", {n, big, len}) & 0xFFFFFFFFu;
        std::optional<std::u16string> value;
        if (got != 0 && got < len) value = read_wide(big);
        (void)ctx_.vmm.virtual_free_internal(big);
        return value;
    }
    std::u16string windows_directory() override {
        constexpr u32 kChars = 260;
        Mark mark(*this);
        const GuestAddr buf = take(kChars * 2);
        if (buf == 0) return {};
        const u64 len = call("kernel32.dll", "GetWindowsDirectoryW", {buf, kChars}) & 0xFFFFFFFFu;
        if (len == 0 || len >= kChars) return {};
        return read_wide(buf);
    }
    std::vector<std::u16string> policy_v4_builds() override {
        std::vector<std::u16string> out;
        auto key = ctx_.registry.open_key(capsule::HKEY_LOCAL_MACHINE,
                                          L"SOFTWARE\\Microsoft\\.NETFramework\\Policy\\v4.0", false);
        if (key.is_err()) return out;
        auto names = ctx_.registry.enum_values(key.value());
        if (names.is_ok()) {
            for (const auto& n : names.value()) out.emplace_back(n.begin(), n.end());
        }
        ctx_.registry.close_key(key.value());
        return out;
    }
    u64 load_library(const std::u16string& path) override {
        Mark mark(*this);
        const GuestAddr p = wide(path);
        return p == 0 ? 0 : call("kernel32.dll", "LoadLibraryW", {p});
    }
    void free_library(u64 module) override { (void)call("kernel32.dll", "FreeLibrary", {module}); }
    u64 get_proc_address(u64 module, const char* name) override {
        Mark mark(*this);
        const GuestAddr n = ansi(name);
        return n == 0 ? 0 : call("kernel32.dll", "GetProcAddress", {module, n});
    }
    u64 get_proc_address_ordinal(u64 module, u16 ordinal) override {
        return call("kernel32.dll", "GetProcAddress", {module, ordinal});
    }
    u64 call(u64 fn, const std::vector<u64>& args) override { return invoke(fn, args); }
    u64 shim_instance() override {
        Mark mark(*this);
        const GuestAddr n = wide(u"mscoree.dll");
        return n == 0 ? 0 : call("kernel32.dll", "GetModuleHandleW", {n});
    }

    /// The process's command line (GetCommandLineW).
    std::u16string command_line() {
        const u64 at = call("kernel32.dll", "GetCommandLineW", {});
        return at == 0 ? std::u16string{} : read_wide(static_cast<GuestAddr>(at));
    }
    /// SetEnvironmentVariableW(name, value).
    void set_environment_variable(const std::u16string& name, const std::u16string& value) {
        Mark mark(*this);
        const GuestAddr n = wide(name);
        // The value may exceed the scratch page (PATH): its own allocation.
        const u32 bytes = static_cast<u32>(((value.size() + 1) * 2 + 0xFFF) & ~usize{0xFFF});
        const GuestAddr v = static_cast<GuestAddr>(ctx_.vmm.virtual_alloc(0, bytes, 0x3000, 0x04));
        if (n == 0 || v == 0) return;
        for (usize i = 0; i <= value.size(); ++i)
            (void)memory_.write_u16(v + i * 2, i < value.size() ? static_cast<u16>(value[i]) : 0);
        (void)call("kernel32.dll", "SetEnvironmentVariableW", {n, v});
        (void)ctx_.vmm.virtual_free_internal(v);
    }
    /// ExitProcess(code); does not return to the guest.
    void exit_process(u32 code) { (void)call("kernel32.dll", "ExitProcess", {code}); }
    /// mono_main(argc, argv) with UTF-8 arguments, in memory that stays
    /// valid for the life of the process (Mono keeps the pointers).
    u64 call_main(u64 fn, const std::vector<std::string>& args) {
        usize bytes = (args.size() + 1) * 8;
        for (const std::string& a : args) bytes += a.size() + 1;
        const u32 size = static_cast<u32>((bytes + 0xFFF) & ~usize{0xFFF});
        const GuestAddr block = static_cast<GuestAddr>(ctx_.vmm.virtual_alloc(0, size, 0x3000, 0x04));
        if (block == 0) return ~0ull;
        const u32 pointer = is64_ ? 8 : 4;
        GuestAddr text = block + static_cast<GuestAddr>((args.size() + 1) * pointer);
        for (usize i = 0; i < args.size(); ++i) {
            if (is64_) (void)memory_.write_u64(block + i * 8, text);
            else (void)memory_.write_u32(block + i * 4, static_cast<u32>(text));
            (void)memory_.write_bytes(text, reinterpret_cast<const Byte*>(args[i].c_str()), args[i].size() + 1);
            text += static_cast<GuestAddr>(args[i].size() + 1);
        }
        if (is64_) (void)memory_.write_u64(block + args.size() * 8, 0);
        else (void)memory_.write_u32(block + args.size() * 4, 0);
        return invoke(fn, {static_cast<u64>(args.size()), block});
    }

    // Scratch strings and export calls for callers of other guest code
    // (the Mono embedding API). Scratch lives until the enclosing Mark ends.
    static constexpr u32 kScratch = 0x2000;

    class Mark {
    public:
        explicit Mark(GuestShimHost& host) : host_(host), cursor_(host.cursor_) {}
        ~Mark() { host_.cursor_ = cursor_; }
        Mark(const Mark&) = delete;
        Mark& operator=(const Mark&) = delete;

    private:
        GuestShimHost& host_;
        u32 cursor_;
    };

    u64 invoke(u64 fn, const std::vector<u64>& args) {
        if (!ctx_.system_program_call) return 0;
        const u64 r = ctx_.system_program_call(static_cast<GuestAddr>(fn), args.data(), args.size(), is64_);
        return is64_ ? r : (r & 0xFFFFFFFFull);
    }
    u64 call(const char* dll, const char* name, const std::vector<u64>& args) {
        auto fn = ctx_.thunk_registry.get_thunk_address(dll, name);
        return fn.is_err() ? 0 : invoke(fn.value(), args);
    }
    GuestAddr take(u32 bytes) {
        if (scratch_ == 0) scratch_ = static_cast<GuestAddr>(ctx_.vmm.virtual_alloc(0, kScratch, 0x3000, 0x04));
        const u32 aligned = (bytes + 15u) & ~15u;
        if (scratch_ == 0 || cursor_ + aligned > kScratch) return 0;
        const GuestAddr at = scratch_ + cursor_;
        cursor_ += aligned;
        return at;
    }
    GuestAddr wide(const std::u16string& text) {
        const GuestAddr at = take(static_cast<u32>((text.size() + 1) * 2));
        for (usize i = 0; at != 0 && i <= text.size(); ++i)
            (void)memory_.write_u16(at + i * 2, i < text.size() ? static_cast<u16>(text[i]) : 0);
        return at;
    }
    GuestAddr ansi(const char* text) {
        const std::string s(text);
        const GuestAddr at = take(static_cast<u32>(s.size() + 1));
        for (usize i = 0; at != 0 && i <= s.size(); ++i)
            (void)memory_.write_u8(at + i, i < s.size() ? static_cast<u8>(s[i]) : 0);
        return at;
    }
    std::u16string read_wide(GuestAddr at) const {
        return winapi::guest_text::read_u16z(memory_, at, 32768, winapi::guest_text::OnFault::Truncate,
                                            winapi::guest_text::OnCap::Truncate).value_or(u"");
    }

    GuestAddr utf8(const std::string& text) {
        const GuestAddr at = take(static_cast<u32>(text.size() + 1));
        if (at != 0) (void)memory_.write_bytes(at, reinterpret_cast<const Byte*>(text.c_str()), text.size() + 1);
        return at;
    }
    GuestMemory& memory() { return memory_; }

private:
    RuntimeContext& ctx_;
    GuestMemory& memory_;
    bool is64_;
    GuestAddr scratch_ = 0;
    u32 cursor_ = 0;
};

inline std::string to_utf8(const std::u16string& text) {
    std::string out;
    for (usize i = 0; i < text.size(); ++i) {
        u32 c = text[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < text.size() && text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (text[i + 1] - 0xDC00);
            ++i;
        }
        if (c < 0x80) out.push_back(static_cast<char>(c));
        else if (c < 0x800) { out.push_back(static_cast<char>(0xC0 | (c >> 6))); out.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
        else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (c >> 18)));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

inline std::optional<std::vector<u8>> read_capsule_file(capsule::Vfs& vfs, const std::string& path) {
    auto opened = vfs.open(path, capsule::AccessMode::Read, capsule::ShareMode::Read,
                           capsule::CreationDisposition::OpenExisting);
    if (opened.is_err()) return std::nullopt;
    std::vector<u8> bytes;
    std::vector<u8> chunk(64 * 1024);
    for (;;) {
        auto n = vfs.read(opened.value(), chunk);
        if (n.is_err()) { (void)vfs.close(opened.value()); return std::nullopt; }
        if (n.value() == 0) break;
        bytes.insert(bytes.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(n.value()));
    }
    (void)vfs.close(opened.value());
    return bytes;
}

/// SdkInstallRoot of an installed Mono (its installer's HKLM\SOFTWARE\Mono,
/// in the registry view of the process's bitness), with a trailing backslash.
inline std::optional<std::wstring> mono_install_root(RuntimeContext& ctx, bool is64) {
    auto key = ctx.registry.open_key(capsule::HKEY_LOCAL_MACHINE,
                                     is64 ? L"SOFTWARE\\Mono" : L"SOFTWARE\\WOW6432Node\\Mono", false);
    if (key.is_err()) return std::nullopt;
    auto value = ctx.registry.query_value(key.value(), L"SdkInstallRoot");
    ctx.registry.close_key(key.value());
    if (value.is_err()) return std::nullopt;
    const auto* text = std::get_if<std::wstring>(&value.value().data);
    if (text == nullptr || text->empty()) return std::nullopt;
    std::wstring root = *text;
    if (root.back() != L'\\') root.push_back(L'\\');
    return root;
}

/// Put Mono's bin directory on this process's PATH before Mono starts. Mono
/// P/Invokes its own native libraries by bare name (libmono-btls-shared for
/// TLS, MonoPosixHelper), which LoadLibrary finds beside the EXE when the
/// program is started through mono.exe; here the program's own EXE starts
/// it, so Mono's bin must be searched the way Mono's command prompt
/// (setmonopath.bat) arranges it. Idempotent.
inline void put_mono_bin_on_path(GuestShimHost& host, const std::u16string& mono_root) {
    const std::u16string bin = mono_root + u"bin";
    const std::optional<std::u16string> current = host.environment_variable(u"PATH");
    const std::u16string path = current.value_or(u"");
    std::u16string lower_path, lower_bin;
    for (char16_t c : path) lower_path.push_back(c >= u'A' && c <= u'Z' ? static_cast<char16_t>(c + 32) : c);
    for (char16_t c : bin) lower_bin.push_back(c >= u'A' && c <= u'Z' ? static_cast<char16_t>(c + 32) : c);
    if ((u";" + lower_path + u";").find(u";" + lower_bin + u";") != std::u16string::npos) return;
    host.set_environment_variable(u"PATH", path.empty() ? bin : bin + u";" + path);
}

}  // namespace vitreo::cli::mscoree_detail
