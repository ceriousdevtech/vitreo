// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_tempnam.cpp
/// @brief _tempnam / _wtempnam and tmpnam.
///
/// Measured on Windows 10.0.26200, identical in msvcrt.dll and ucrtbase.dll,
/// x86 and x64 (tests/winapi/msvcrt/oracle/crt_m1c_probe "r" rows):
///  * the directory is TMP when it names an existing path, else the `dir`
///    argument when it exists, else "\" (P_tmpdir). A TMP or `dir` that does
///    not exist leaves errno ENOENT behind even though the call succeeds;
///    `dir` is not looked at when TMP is usable;
///  * the name is directory + "\" (unless it already ends in a separator) +
///    prefix + a decimal number; nothing is created;
///  * the number comes from one counter per DLL shared by the narrow and wide
///    forms: it restarts at 1 whenever the prefix is longer than the previous
///    call's, is incremented before use, and keeps incrementing past names
///    that exist;
///  * the result is malloc'd (the caller frees it).

#include "winapi/msvcrt/system/crt_environment.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "capsule/vfs/vfs.hpp"
#include "ipc/hwnd_registry.hpp"

#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <string>
#include <utility>

namespace vitreo::winapi::inline msvcrt {

namespace {

constexpr u32 kEnoent = 2;
constexpr u32 kEexist = 17;
constexpr u64 kTmpMax = 32767;

struct TempnamCounter {
    std::mutex lock;
    u64 offset = 1;
    usize previous_prefix_length = 0;
};

} // namespace

namespace {

/// What the _tempnam pair shares: the environment (TMP, the CRT heap), the
/// capsule file system, and the one counter per DLL of both forms.
struct CrtTempnamCtx {
    CrtEnvironmentManager& env;
    capsule::Vfs& vfs;
    std::shared_ptr<TempnamCounter> counter;
};

template <bool Wide>
void msvcrt_tempnam(Marshaler& m, CrtTempnamCtx& c) {
    CrtMemoryManager& mem = c.env.memory_manager();
    const auto read = [&](GuestAddr at) -> std::optional<std::string> {
        if (at == 0) return std::nullopt;
        auto text = Wide ? m.read_wide_string(at) : m.read_ansi_string(at);
        if (text.is_err()) return std::nullopt;
        return text.value();
    };
    const auto exists = [&](const std::string& path) {
        return c.vfs.stat(path).is_ok();
    };
    const std::optional<std::string> dir_arg = read(m.arg_ptr(0));
    const std::string prefix = read(m.arg_ptr(1)).value_or("");

    std::string dir;
    const std::optional<std::string> tmp = c.env.value("TMP");
    if (tmp && !tmp->empty()) {
        if (exists(*tmp)) dir = *tmp;
        else mem.set_errno(kEnoent);
    }
    if (dir.empty() && dir_arg) {
        if (exists(*dir_arg)) dir = *dir_arg;
        else mem.set_errno(kEnoent);
    }
    if (dir.empty()) dir = "\\";
    if (dir.back() != '\\' && dir.back() != '/') dir += '\\';

    std::string name;
    {
        std::lock_guard<std::mutex> guard(c.counter->lock);
        if (c.counter->previous_prefix_length < prefix.size()) c.counter->offset = 1;
        c.counter->previous_prefix_length = prefix.size();
        const u64 first = c.counter->offset;
        for (;;) {
            ++c.counter->offset;
            if (c.counter->offset - first > kTmpMax) {
                mem.set_errno(kEexist);
                m.set_return(0);
                return;
            }
            name = dir + prefix + std::to_string(c.counter->offset);
            if (!exists(name)) break;
        }
    }
    std::u16string units;
    if (Wide) {
        // UTF-8 -> UTF-16 for the guest copy.
        for (usize i = 0; i < name.size();) {
            u32 cp = static_cast<u8>(name[i]);
            usize len = cp < 0x80 ? 1 : cp < 0xE0 ? 2 : cp < 0xF0 ? 3 : 4;
            if (len > 1) cp &= (0xFF >> (len + 1));
            for (usize k = 1; k < len && i + k < name.size(); ++k)
                cp = (cp << 6) | (static_cast<u8>(name[i + k]) & 0x3F);
            i += len;
            if (cp >= 0x10000) {
                cp -= 0x10000;
                units.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
                units.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
            } else {
                units.push_back(static_cast<char16_t>(cp));
            }
        }
    }
    const u64 bytes = Wide ? (units.size() + 1) * 2 : name.size() + 1;
    const GuestAddr block = mem.crt_malloc(bytes);
    if (block == 0) { mem.set_errno(12); m.set_return(0); return; }  // ENOMEM
    if (Wide) {
        for (usize i = 0; i <= units.size(); ++i)
            (void)m.write_u16(block + 2 * i, i < units.size() ? units[i] : 0);
    } else {
        (void)m.write_ansi_string(block, name);
    }
    m.set_return(block);
}

/// `n` in lower-case base @p radix, as _ultoa writes it.
std::string to_radix(u64 n, u32 radix) {
    static constexpr char kDigits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    std::string out;
    do { out.insert(out.begin(), kDigits[n % radix]); n /= radix; } while (n != 0);
    return out;
}

/// The value of the lower-case base @p radix digits in @p text (0 for "").
u64 from_radix(std::string_view text, u32 radix) {
    u64 value = 0;
    for (const char c : text) {
        const u32 digit = c >= '0' && c <= '9' ? static_cast<u32>(c - '0')
                                               : static_cast<u32>(c - 'a' + 10);
        value = value * radix + digit;
    }
    return value;
}

/// The directory GetTempPath reports (Learn GetTempPathA: the first of TMP,
/// TEMP, USERPROFILE, then the Windows directory), with a trailing '\'.
std::string temp_directory(CrtEnvironmentManager& env) {
    std::string dir;
    for (const char* name : {"TMP", "TEMP", "USERPROFILE"}) {
        if (auto value = env.value(name); value && !value->empty()) { dir = *value; break; }
    }
    if (dir.empty()) dir = env.value("SystemRoot").value_or("C:\\Windows");
    if (dir.back() != '\\' && dir.back() != '/') dir += '\\';
    return dir;
}

// char* tmpnam(char* str)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/tempnam-wtempnam-tmpnam-wtmpnam
// Returns a name no file has, in str or (str NULL) an internal static
// buffer, without creating the file; errno is left alone.
//  * msvcrt.dll (msvcrt_staples_probe tmpnam rows, x86 = x64): the first
//    name is "\s" + the process id in base 32 + "." ("\sl7g."), every
//    later call appends or advances a base-32 counter (".1" ... ".v",
//    ".10"), skipping names that exist; after TMP_MAX (32767) names NULL.
//  * ucrtbase.dll (the UCRT source shipped in the Windows SDK, stdio/
//    tmpfile.cpp): the temp directory + "s" + the process id in base 36 +
//    ".0", advanced in base 36; a temp directory longer than
//    L_tmpnam (260) - 22 characters yields "".
struct TmpnamState {
    std::mutex lock;
    std::string name;
    u64 count = 0;
    GuestAddr buffer = 0;
};

struct CrtTmpnamCtx {
    CrtEnvironmentManager& env;
    capsule::Vfs& vfs;
    std::shared_ptr<TmpnamState> state;
};

void msvcrt_tmpnam(Marshaler& m, CrtTmpnamCtx& c) {
    constexpr usize kUcrtLTmpnam = 260;
    constexpr usize kMsvcrtBuffer = 16;  // "\s" + 7 + "." + 3 + NUL
    constexpr u64 kMsvcrtTmpMax = 32767;
    const bool msvcrt = CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt;
    const u32 radix = msvcrt ? 32 : 36;
    CrtMemoryManager& mem = c.env.memory_manager();
    const GuestAddr caller = m.arg_ptr(0);
    std::lock_guard<std::mutex> guard(c.state->lock);
    std::string& name = c.state->name;
    const auto advance = [&] {
        const usize dot = name.rfind('.');
        name = name.substr(0, dot + 1) +
               to_radix(from_radix(std::string_view(name).substr(dot + 1), radix) + 1, radix);
        ++c.state->count;
    };
    if (name.empty()) {
        const std::string pid = to_radix(ipc::guest_process_id(), radix);
        if (msvcrt) {
            name = "\\s" + pid + ".";
        } else {
            const std::string dir = temp_directory(c.env);
            if (dir.size() <= kUcrtLTmpnam - 22) name = dir + "s" + pid + ".0";
        }
        c.state->count = 0;
    } else {
        advance();
    }
    while (!name.empty() && c.vfs.stat(name).is_ok()) {
        if (msvcrt && c.state->count >= kMsvcrtTmpMax) {
            m.set_return(0);
            return;
        }
        advance();
    }
    if (msvcrt && c.state->count > kMsvcrtTmpMax) {
        m.set_return(0);
        return;
    }
    GuestAddr out = caller;
    if (out == 0) {
        if (c.state->buffer == 0) {
            c.state->buffer = mem.crt_malloc(msvcrt ? kMsvcrtBuffer : kUcrtLTmpnam);
        }
        out = c.state->buffer;
        if (out == 0) {
            mem.set_errno(12);  // ENOMEM
            m.set_return(0);
            return;
        }
    }
    if (m.write_ansi_string(out, name).is_err()) {
        (void)m.raise_access_violation(true, out);
        return;
    }
    m.set_return(out);
}

constexpr ExportRow<CrtTempnamCtx> kCrtTempnamExports[] = {
    row<CrtTempnamCtx, msvcrt_tempnam<false>>("_tempnam", 0, 0),
    row<CrtTempnamCtx, msvcrt_tempnam<true>>("_wtempnam", 0, 0),
};

constexpr ExportRow<CrtTmpnamCtx> kCrtTmpnamExports[] = {
    row<CrtTmpnamCtx, msvcrt_tmpnam>("tmpnam", 0, 0),
};

}  // namespace

void add_crt_tempnam_exports(DllExports& exports, CrtEnvironmentManager& env, capsule::Vfs& vfs) {
    auto counter = std::make_shared<TempnamCounter>();
    append_rows(exports, kCrtTempnamExports,
                std::make_shared<CrtTempnamCtx>(CrtTempnamCtx{env, vfs, std::move(counter)}));
    append_rows(exports, kCrtTmpnamExports,
                std::make_shared<CrtTmpnamCtx>(
                    CrtTmpnamCtx{env, vfs, std::make_shared<TmpnamState>()}));
}

} // namespace vitreo::winapi::msvcrt
