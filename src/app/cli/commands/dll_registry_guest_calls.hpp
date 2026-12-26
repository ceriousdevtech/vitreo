// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// DLL registry part: the guest-call helper the system programs
// (vitreo_sysprog.dll) use to run their Win32 calls in the program's process.
#pragma once

#include "dll_registry_internal.hpp"

#include "core/memory/guest_memory.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vitreo::cli {

/// A system program's guest operations: calls of guest-visible exports with
/// arguments in a scratch block of the program's own process.
class GuestProgramCalls {
public:
    GuestProgramCalls(RuntimeContext& ctx, GuestMemory& memory, bool is64) : ctx_(ctx), memory_(memory), is64_(is64) {
        scratch_ = static_cast<GuestAddr>(ctx_.vmm.virtual_alloc(0, kScratch, 0x3000, 0x04));
    }
    ~GuestProgramCalls() {
        if (scratch_ != 0) (void)ctx_.vmm.virtual_free_internal(scratch_);
    }
    GuestProgramCalls(const GuestProgramCalls&) = delete;
    GuestProgramCalls& operator=(const GuestProgramCalls&) = delete;

    [[nodiscard]] bool usable() const { return scratch_ != 0 && static_cast<bool>(ctx_.system_program_call); }

protected:
    static constexpr u32 kScratch = 0x10000;

    /// Returns the scratch taken during one operation when it ends.
    class Mark {
    public:
        explicit Mark(GuestProgramCalls& host) : host_(host), cursor_(host.cursor_) {}
        ~Mark() { host_.cursor_ = cursor_; }
        Mark(const Mark&) = delete;
        Mark& operator=(const Mark&) = delete;

    private:
        GuestProgramCalls& host_;
        u32 cursor_;
    };

    [[nodiscard]] u64 read_ptr(GuestAddr at) const {
        return is64_ ? memory_.read_u64(at).value_or(0) : memory_.read_u32(at).value_or(0);
    }
    u64 invoke(u64 fn, std::vector<u64> args) {
        const u64 r = ctx_.system_program_call(static_cast<GuestAddr>(fn), args.data(), args.size(), is64_);
        return is64_ ? r : (r & 0xFFFFFFFFull);
    }
    u64 call(const char* dll, const char* name, std::vector<u64> args) {
        auto fn = ctx_.thunk_registry.get_thunk_address(dll, name);
        if (fn.is_err()) return 0;
        return invoke(fn.value(), std::move(args));
    }
    GuestAddr wide(const std::u16string& text) {
        const GuestAddr at = take(static_cast<u32>((text.size() + 1) * 2));
        for (usize i = 0; at != 0 && i <= text.size(); ++i) {
            (void)memory_.write_u16(at + i * 2, i < text.size() ? static_cast<u16>(text[i]) : 0);
        }
        return at;
    }
    GuestAddr ansi(const char* text) {
        const std::string s(text);
        const GuestAddr at = take(static_cast<u32>(s.size() + 1));
        for (usize i = 0; at != 0 && i <= s.size(); ++i) {
            (void)memory_.write_u8(at + i, i < s.size() ? static_cast<u8>(s[i]) : 0);
        }
        return at;
    }
    /// @p text in the ANSI code page (WideCharToMultiByte CP_ACP), or 0.
    GuestAddr ansi_acp(const std::u16string& text) {
        constexpr u64 CP_ACP = 0;
        const GuestAddr src = wide(text);
        if (src == 0) return 0;
        const u64 need = call("kernel32.dll", "WideCharToMultiByte", {CP_ACP, 0, src, is64_ ? ~0ull : 0xFFFFFFFFull, 0, 0, 0, 0});
        if (need == 0) return 0;
        const GuestAddr dst = take(static_cast<u32>(need));
        if (dst == 0) return 0;
        (void)call("kernel32.dll", "WideCharToMultiByte", {CP_ACP, 0, src, is64_ ? ~0ull : 0xFFFFFFFFull, dst, need, 0, 0});
        return dst;
    }
    GuestAddr take(u32 bytes) {
        const u32 aligned = (bytes + 15u) & ~15u;
        if (scratch_ == 0 || cursor_ + aligned > kScratch) return 0;
        const GuestAddr at = scratch_ + cursor_;
        cursor_ += aligned;
        return at;
    }
    [[nodiscard]] std::u16string read_wide(GuestAddr at, u64 chars) const {
        std::u16string out;
        for (u64 i = 0; i < chars; ++i) out.push_back(static_cast<char16_t>(memory_.read_u16(at + i * 2).value_or(0)));
        return out;
    }

    u16 machine_of(const std::u16string& path) {
        // CreateFileW(GENERIC_READ, FILE_SHARE_READ|FILE_SHARE_WRITE,
        // OPEN_EXISTING); the DOS header's e_lfanew, then "PE\0\0" and the
        // IMAGE_FILE_HEADER Machine that follows it.
        constexpr u64 GENERIC_READ = 0x80000000ull, SHARE_RW = 0x3, OPEN_EXISTING = 3, FILE_BEGIN = 0;
        const Mark mark(*this);
        const GuestAddr name = wide(path);
        const GuestAddr buf = take(64);
        const GuestAddr got = take(4);
        if (name == 0 || buf == 0 || got == 0) return 0;
        const u64 file = call("kernel32.dll", "CreateFileW", {name, GENERIC_READ, SHARE_RW, 0, OPEN_EXISTING, 0, 0});
        if (file == 0 || file == (is64_ ? ~0ull : 0xFFFFFFFFull)) return 0;
        auto read = [&](u32 offset, u32 bytes) {
            return (call("kernel32.dll", "SetFilePointer", {file, offset, 0, FILE_BEGIN}) & 0xFFFFFFFFull) == offset &&
                   call("kernel32.dll", "ReadFile", {file, buf, bytes, got, 0}) != 0 &&
                   memory_.read_u32(got).value_or(0) == bytes;
        };
        u16 machine = 0;
        if (read(0, 64) && memory_.read_u16(buf).value_or(0) == 0x5A4D /* "MZ" */) {
            const u32 lfanew = memory_.read_u32(buf + 0x3C).value_or(0);
            if (read(lfanew, 6) && memory_.read_u32(buf).value_or(0) == 0x00004550 /* "PE\0\0" */) {
                machine = memory_.read_u16(buf + 4).value_or(0);
            }
        }
        (void)call("kernel32.dll", "CloseHandle", {file});
        return machine;
    }

    /// Start the other bitness's copy of @p program (SysWOW64 from 64-bit,
    /// the native System32 through Sysnative from 32-bit: WOW64 file-system
    /// redirection) with @p command_line and wait for it.
    std::optional<u32> run_other_program(const char16_t* program, const std::u16string& command_line) {
        constexpr u32 kMaxPath = 260;
        constexpr u64 INFINITE = 0xFFFFFFFF;
        const u32 si_size = is64_ ? 104 : 68;  // sizeof(STARTUPINFOW)
        const u32 pi_size = is64_ ? 24 : 16;   // sizeof(PROCESS_INFORMATION)
        const Mark mark(*this);
        const GuestAddr dir = take(kMaxPath * 2);
        if (dir == 0) return std::nullopt;
        const u64 len = call("kernel32.dll", "GetWindowsDirectoryW", {dir, kMaxPath});
        if (len == 0 || len >= kMaxPath) return std::nullopt;
        std::u16string app = read_wide(dir, len);
        app += is64_ ? u"\\SysWOW64\\" : u"\\Sysnative\\";
        app += program;
        const GuestAddr app_at = wide(app);
        const GuestAddr cmd_at = wide(command_line);  // CreateProcessW may write to it
        const GuestAddr si = take(si_size);
        const GuestAddr pi = take(pi_size);
        const GuestAddr code = take(4);
        if (app_at == 0 || cmd_at == 0 || si == 0 || pi == 0 || code == 0) return std::nullopt;
        for (u32 i = 0; i < si_size; i += 4) (void)memory_.write_u32(si + i, 0);
        (void)memory_.write_u32(si, si_size);
        if (call("kernel32.dll", "CreateProcessW", {app_at, cmd_at, 0, 0, 0, 0, 0, 0, si, pi}) == 0) return std::nullopt;
        const u64 process = read_ptr(pi);
        (void)call("kernel32.dll", "CloseHandle", {read_ptr(pi + (is64_ ? 8 : 4))});
        (void)call("kernel32.dll", "WaitForSingleObject", {process, INFINITE});
        std::optional<u32> exit_code;
        if (call("kernel32.dll", "GetExitCodeProcess", {process, code}) != 0) exit_code = memory_.read_u32(code).value_or(0);
        (void)call("kernel32.dll", "CloseHandle", {process});
        return exit_code;
    }

    RuntimeContext& ctx_;
    GuestMemory& memory_;
    bool is64_;
    GuestAddr scratch_ = 0;
    u32 cursor_ = 0;
};

}  // namespace vitreo::cli
