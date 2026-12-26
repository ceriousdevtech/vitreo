// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_spawn.cpp
/// @brief _execl/_execle/_execlp/_execlpe/_execv/_execve/_execvp/_execvpe,
///        _spawnl/_spawnle/_spawnlp/_spawnlpe/_spawnv/_spawnve/_spawnvp/
///        _spawnvpe, their _w forms, _cwait, system and _wsystem. (_popen,
///        _wpopen and _pclose are FILE streams: crt_stdio_popen_registration.cpp.)
///
/// Measured on Windows 10.0.26200, msvcrt.dll and ucrtbase.dll, x86 and x64
/// (tests/winapi/msvcrt/oracle/crt_m1c_probe "r" _spawnv rows, "C"/"V" rows
/// a spawned probe printed, and "Y"/"X" rows of exec run in a child):
///  * a NULL name, NULL argv, argv[0] NULL or "", an empty name, or a mode
///    other than _P_WAIT/_P_NOWAIT/_P_OVERLAY/_P_NOWAITO/_P_DETACH: -1 and
///    EINVAL (ucrtbase calls the handler);
///  * the command line is argv joined with single spaces, nothing quoted (an
///    empty argument leaves two spaces);
///  * with envp the child's block is the parent's "=X:" current-directory
///    variables, then envp, then SystemRoot from the parent when envp has
///    none; without envp the child inherits;
///  * a name with an extension is used as given, and only .com, .exe, .bat
///    and .cmd may run (an existing file with any other extension: ENOEXEC);
///    without one, .com, .exe, .bat and .cmd are tried in turn. A missing
///    file or a directory: ENOENT. The *p forms search the current directory
///    then PATH when the name has no path part;
///  * _P_WAIT returns the exit code; _P_NOWAIT and _P_NOWAITO the process
///    handle; _P_DETACH 0 (DETACHED_PROCESS); _P_OVERLAY (every _exec) ends
///    the caller with exit code 0 once the child is created;
///  * _cwait(status, handle, action) waits, stores the exit code, closes the
///    handle and returns it; a handle that is not a process: -1, ECHILD and
///    *status = -1 (msvcrt.dll leaves *status alone unless the handle is 0).

#include "winapi/msvcrt/runtime/crt_spawn.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/system/crt_environment.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "capsule/vfs/vfs.hpp"
#include "vitreo/case_fold.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline msvcrt {

namespace {

constexpr u32 kEnoent = 2;
constexpr u32 kEnoexec = 8;
constexpr u32 kEchild = 10;
constexpr u32 kEnomem = 12;
constexpr u32 kEacces = 13;
constexpr u32 kEinval = 22;

constexpr i32 P_WAIT = 0, P_NOWAIT = 1, P_OVERLAY = 2, P_NOWAITO = 3, P_DETACH = 4;
constexpr u32 DETACHED_PROCESS = 0x00000008u;
constexpr u32 CREATE_UNICODE_ENVIRONMENT = 0x00000400u;
constexpr u32 INFINITE_WAIT = 0xFFFFFFFFu;

/// The extension of the final path component ("" when none).
std::string extension_of(const std::string& path) {
    const usize slash = path.find_last_of("\\/:");
    const usize dot = path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return {};
    return ascii_to_lower(path.substr(dot));
}

std::u16string to_utf16(const std::string& utf8) {
    std::u16string out;
    for (usize i = 0; i < utf8.size();) {
        u32 cp = static_cast<u8>(utf8[i]);
        const usize len = cp < 0x80 ? 1 : cp < 0xE0 ? 2 : cp < 0xF0 ? 3 : 4;
        if (len > 1) cp &= (0xFFu >> (len + 1));
        for (usize k = 1; k < len && i + k < utf8.size(); ++k)
            cp = (cp << 6) | (static_cast<u8>(utf8[i + k]) & 0x3Fu);
        i += len;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}

u32 errno_for_win32(u32 error) {
    switch (error) {
    case 2: case 3: case 15: case 18: case 206: return kEnoent;  // file/path/drive/name
    case 5: case 19: case 32: case 33: return kEacces;
    case 8: case 14: return kEnomem;
    case 11: case 193: case 216: return kEnoexec;                // bad format / exe
    default: return kEinval;
    }
}

struct SpawnRequest {
    i32 mode = P_WAIT;
    std::optional<std::string> name;
    std::vector<std::string> argv;
    bool argv_null = false;
    bool argv0_null = false;
    bool have_envp = false;
    std::vector<std::string> envp;
    bool search_path = false;
};

} // namespace

namespace {

/// What the spawn family reaches: the CRT heap and guest caller, the
/// environment (PATH), the capsule file system, and the kernel32 services.
struct CrtSpawnCtx {
    CrtMemoryManager& mem;
    CrtEnvironmentManager& env;
    capsule::Vfs& vfs;
    std::shared_ptr<CrtSpawnServices> svc;
};

/// The spawn's result: the value to return, or nullopt when the invalid-
/// parameter handler ended the call (the UCRT's fast fail).
using SpawnResult = std::optional<u64>;

SpawnResult spawn_fail(CrtMemoryManager& mem, u32 error, bool handler) {
    mem.set_errno(error);
    if (handler && !mem.invalid_parameter()) return std::nullopt;
    return ~u64{0};
}

// Resolve the image to run, or the errno that stops the spawn.
u32 spawn_resolve(capsule::Vfs& vfs, CrtEnvironmentManager& env, const SpawnRequest& r,
                  std::string& image) {
    const std::string& name = *r.name;
    const auto is_file = [&vfs](const std::string& p) -> int {
        auto st = vfs.stat(p);
        if (st.is_err()) return 0;
        return (static_cast<u32>(st.value().attributes) & 0x10u) != 0 ? 2 : 1;  // directory
    };
    const auto try_candidates = [&](const std::string& base, u32& error) -> bool {
        const std::string ext = extension_of(base);
        if (!ext.empty()) {
            const int kind = is_file(base);
            if (kind == 1) {
                if (ext != ".com" && ext != ".exe" && ext != ".bat" && ext != ".cmd") {
                    error = kEnoexec;
                    return false;
                }
                image = base;
                return true;
            }
            return false;
        }
        for (const char* e : {".com", ".exe", ".bat", ".cmd"}) {
            if (is_file(base + e) == 1) { image = base + e; return true; }
        }
        return false;
    };
    u32 error = 0;
    const bool has_path = name.find_first_of("\\/:") != std::string::npos;
    if (try_candidates(name, error)) return 0;
    if (error != 0) return error;
    if (r.search_path && !has_path) {
        const std::string path = env.value("PATH").value_or("");
        usize start = 0;
        while (start <= path.size()) {
            usize end = path.find(';', start);
            if (end == std::string::npos) end = path.size();
            std::string dir = path.substr(start, end - start);
            start = end + 1;
            if (dir.empty()) continue;
            if (dir.back() != '\\' && dir.back() != '/') dir += '\\';
            if (try_candidates(dir + name, error)) return 0;
            if (error != 0) return error;
        }
    }
    return kEnoent;
}

SpawnResult spawn_run(Marshaler& m, CrtSpawnCtx& c, const SpawnRequest& r) {
    if (!r.name || r.argv_null || r.argv0_null || r.argv.empty() || r.argv[0].empty() ||
        r.name->empty()) {
        return spawn_fail(c.mem, kEinval, true);
    }
    if (r.mode != P_WAIT && r.mode != P_NOWAIT && r.mode != P_OVERLAY &&
        r.mode != P_NOWAITO && r.mode != P_DETACH) {
        return spawn_fail(c.mem, kEinval, true);
    }
    std::string image;
    if (const u32 error = spawn_resolve(c.vfs, c.env, r, image)) return spawn_fail(c.mem, error, false);

    std::string command_line;
    for (usize i = 0; i < r.argv.size(); ++i) {
        if (i) command_line += ' ';
        command_line += r.argv[i];
    }
    std::u16string block;
    if (r.have_envp) {
        std::vector<std::pair<std::string, std::string>> parent;
        if (c.svc->environment) parent = c.svc->environment();
        bool system_root = false;
        for (const auto& [name, value] : parent) {
            if (!name.empty() && name[0] == '=') block += to_utf16(name + "=" + value) + u'\0';
        }
        for (const std::string& e : r.envp) {
            if (ascii_to_lower(e.substr(0, 11)) == "systemroot=") system_root = true;
            block += to_utf16(e) + u'\0';
        }
        if (!system_root) {
            for (const auto& [name, value] : parent)
                if (ascii_to_lower(name) == "systemroot") { block += to_utf16(name + "=" + value) + u'\0'; break; }
        }
        block += u'\0';
    }

    const GuestAddr create = c.svc->kernel32_export ? c.svc->kernel32_export("CreateProcessW") : 0;
    const GuestAddr wait = c.svc->kernel32_export ? c.svc->kernel32_export("WaitForSingleObject") : 0;
    const GuestAddr exit_code = c.svc->kernel32_export ? c.svc->kernel32_export("GetExitCodeProcess") : 0;
    const GuestAddr close = c.svc->kernel32_export ? c.svc->kernel32_export("CloseHandle") : 0;
    if (create == 0 || close == 0 || !c.mem.has_guest_caller()) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED msvcrt!_spawnv: no guest "
                                 "kernel32!CreateProcessW to call\n");
        }
        return spawn_fail(c.mem, kEnomem, false);
    }

    // The descriptors the child inherits (STARTUPINFO cbReserved2 /
    // lpReserved2; crt_stdio_ioinfo.cpp stdio_inheritance_block): _P_DETACH
    // leaves out 0-2. A table too large for the 16-bit size is ENOMEM.
    const bool x64 = m.cpu_is_64bit();
    std::vector<u8> inherited;
    if (c.svc->inheritance_block) {
        auto table = c.svc->inheritance_block(x64, r.mode != P_DETACH);
        if (!table) return spawn_fail(c.mem, kEnomem, false);
        inherited = std::move(*table);
    }

    // Guest scratch: app name, command line, environment, STARTUPINFOW,
    // PROCESS_INFORMATION, exit-code cell, inheritance block.
    const std::u16string app16 = to_utf16(image);
    const std::u16string cmd16 = to_utf16(command_line);
    const u64 si_size = x64 ? 104 : 68;
    const u64 pi_size = x64 ? 24 : 16;
    const u64 app_off = 0;
    const u64 cmd_off = (app16.size() + 1) * 2;
    const u64 env_off = cmd_off + (cmd16.size() + 1) * 2;
    const u64 si_off = (env_off + block.size() * 2 + 15) & ~u64{15};
    const u64 pi_off = si_off + si_size;
    const u64 code_off = pi_off + pi_size;
    const u64 block_off = code_off + 8;
    const GuestAddr scratch = c.mem.crt_malloc(block_off + inherited.size());
    if (scratch == 0) return spawn_fail(c.mem, kEnomem, false);
    auto put16 = [&](u64 off, const std::u16string& s, bool terminate) {
        for (usize i = 0; i < s.size(); ++i) (void)m.write_u16(scratch + off + 2 * i, s[i]);
        if (terminate) (void)m.write_u16(scratch + off + 2 * s.size(), 0);
    };
    put16(app_off, app16, true);
    put16(cmd_off, cmd16, true);
    if (r.have_envp) put16(env_off, block, false);
    for (u64 i = 0; i < si_size + pi_size + 8; ++i) (void)m.write_u8(scratch + si_off + i, 0);
    (void)m.write_u32(scratch + si_off, static_cast<u32>(si_size));
    if (!inherited.empty()) {
        (void)m.memory().write_bytes(scratch + block_off,
                                     reinterpret_cast<const Byte*>(inherited.data()),
                                     inherited.size());
        // cbReserved2 at 66 / 50, lpReserved2 at 72 / 52 (STARTUPINFOW).
        (void)m.write_u16(scratch + si_off + (x64 ? 66 : 50), static_cast<u16>(inherited.size()));
        if (x64) (void)m.write_u64(scratch + si_off + 72, scratch + block_off);
        else (void)m.write_u32(scratch + si_off + 52, static_cast<u32>(scratch + block_off));
    }

    const u32 flags = (r.mode == P_DETACH ? DETACHED_PROCESS : 0u) |
                      (r.have_envp ? CREATE_UNICODE_ENVIRONMENT : 0u);
    const u64 args[10] = {scratch + app_off, scratch + cmd_off, 0, 0, 1 /*inherit*/, flags,
                          r.have_envp ? scratch + env_off : 0, 0, scratch + si_off,
                          scratch + pi_off};
    set_last_error(0);
    const u64 ok = c.mem.call_guest(create, args, 10) & 0xFFFFFFFFu;
    if (ok == 0) {
        const u32 error = get_last_error();
        c.mem.crt_free(scratch);
        return spawn_fail(c.mem, errno_for_win32(error), false);
    }
    const u64 process = x64 ? m.read_u64(scratch + pi_off).value_or(0)
                            : m.read_u32(scratch + pi_off).value_or(0);
    const u64 thread = x64 ? m.read_u64(scratch + pi_off + 8).value_or(0)
                           : m.read_u32(scratch + pi_off + 4).value_or(0);
    { const u64 a[1] = {thread}; (void)c.mem.call_guest(close, a, 1); }
    u64 result = 0;
    if (r.mode == P_OVERLAY) {
        c.mem.crt_free(scratch);
        c.mem.terminate_process(0);
        return std::nullopt;
    }
    if (r.mode == P_WAIT) {
        { const u64 a[2] = {process, INFINITE_WAIT}; (void)c.mem.call_guest(wait, a, 2); }
        { const u64 a[2] = {process, scratch + code_off}; (void)c.mem.call_guest(exit_code, a, 2); }
        result = static_cast<u64>(static_cast<i64>(static_cast<i32>(
            m.read_u32(scratch + code_off).value_or(0))));
        { const u64 a[1] = {process}; (void)c.mem.call_guest(close, a, 1); }
    } else if (r.mode == P_DETACH) {
        { const u64 a[1] = {process}; (void)c.mem.call_guest(close, a, 1); }
        result = 0;
    } else {
        result = process;
    }
    c.mem.crt_free(scratch);
    return x64 ? result : (result & 0xFFFFFFFFu);
}

// Argument readers. The wide forms (_wspawn*, _wexec*, _wsystem) take
// wchar_t strings; both are carried as UTF-8 to CreateProcessW.
std::optional<std::string> read_str(Marshaler& m, GuestAddr at, bool wide = false) {
    if (at == 0) return std::nullopt;
    auto s = wide ? m.read_wide_string(at) : m.read_ansi_string(at);
    if (s.is_err()) return std::nullopt;
    return s.value();
}
// A NULL-terminated pointer array.
std::vector<std::string> read_vector(Marshaler& m, GuestAddr at, bool& first_null,
                                     bool wide = false) {
    std::vector<std::string> out;
    first_null = false;
    const u64 step = m.cpu_is_64bit() ? 8 : 4;
    for (u64 i = 0; i < 4096; ++i) {
        const u64 p = m.cpu_is_64bit() ? m.read_u64(at + i * step).value_or(0)
                                       : m.read_u32(at + i * step).value_or(0);
        if (p == 0) { if (i == 0) first_null = true; break; }
        out.push_back(read_str(m, p, wide).value_or(""));
    }
    return out;
}

struct SpawnForm { const char* name; bool spawn; bool list; bool path; bool envp; bool wide = false; };
constexpr SpawnForm kSpawnForms[] = {
    {"_execl", false, true, false, false},   {"_execle", false, true, false, true},
    {"_execlp", false, true, true, false},   {"_execlpe", false, true, true, true},
    {"_execv", false, false, false, false},  {"_execve", false, false, false, true},
    {"_execvp", false, false, true, false},  {"_execvpe", false, false, true, true},
    {"_spawnl", true, true, false, false},   {"_spawnle", true, true, false, true},
    {"_spawnlp", true, true, true, false},   {"_spawnlpe", true, true, true, true},
    {"_spawnv", true, false, false, false},  {"_spawnve", true, false, false, true},
    {"_spawnvp", true, false, true, false},  {"_spawnvpe", true, false, true, true},
    // The wchar_t forms: the same contract (Learn _spawn, _wspawn functions;
    // batch_process_probe wspawnv_wait).
    {"_wexecl", false, true, false, false, true},   {"_wexecle", false, true, false, true, true},
    {"_wexeclp", false, true, true, false, true},   {"_wexeclpe", false, true, true, true, true},
    {"_wexecv", false, false, false, false, true},  {"_wexecve", false, false, false, true, true},
    {"_wexecvp", false, false, true, false, true},  {"_wexecvpe", false, false, true, true, true},
    {"_wspawnl", true, true, false, false, true},   {"_wspawnle", true, true, false, true, true},
    {"_wspawnlp", true, true, true, false, true},   {"_wspawnlpe", true, true, true, true, true},
    {"_wspawnv", true, false, false, false, true},  {"_wspawnve", true, false, false, true, true},
    {"_wspawnvp", true, false, true, false, true},  {"_wspawnvpe", true, false, true, true, true},
};

/// One kSpawnForms entry; @p I indexes it.
template <usize I>
void msvcrt_spawn_form(Marshaler& m, CrtSpawnCtx& c) {
    constexpr const SpawnForm& form = kSpawnForms[I];
    SpawnRequest r;
    usize next = 0;
    r.mode = form.spawn ? static_cast<i32>(static_cast<u32>(m.arg(next++))) : P_OVERLAY;
    r.name = read_str(m, m.arg_ptr(next++), form.wide);
    r.search_path = form.path;
    if (form.list) {
        // name, arg0, arg1, ..., NULL [, envp]
        for (usize i = 0; i < 4096; ++i) {
            const GuestAddr p = m.arg_ptr(next++);
            if (p == 0) { if (i == 0) r.argv0_null = true; break; }
            r.argv.push_back(read_str(m, p, form.wide).value_or(""));
        }
        if (form.envp) {
            const GuestAddr envp = m.arg_ptr(next++);
            if (envp != 0) {
                bool unused = false;
                r.have_envp = true;
                r.envp = read_vector(m, envp, unused, form.wide);
            }
        }
    } else {
        const GuestAddr argv = m.arg_ptr(next++);
        if (argv == 0) r.argv_null = true;
        else r.argv = read_vector(m, argv, r.argv0_null, form.wide);
        if (form.envp) {
            const GuestAddr envp = m.arg_ptr(next++);
            if (envp != 0) {
                bool unused = false;
                r.have_envp = true;
                r.envp = read_vector(m, envp, unused, form.wide);
            }
        }
    }
    if (const SpawnResult result = spawn_run(m, c, r)) m.set_return(*result);
}

// intptr_t _cwait(int* status, intptr_t process, int action)
void msvcrt_cwait(Marshaler& m, CrtSpawnCtx& c) {
    const GuestAddr status = m.arg_ptr(0);
    const u64 process = m.cpu_is_64bit() ? m.arg(1) : static_cast<u32>(m.arg(1));
    const bool msvcrt = CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt;
    const GuestAddr wait = c.svc->kernel32_export ? c.svc->kernel32_export("WaitForSingleObject") : 0;
    const GuestAddr exit_code = c.svc->kernel32_export ? c.svc->kernel32_export("GetExitCodeProcess") : 0;
    const GuestAddr close = c.svc->kernel32_export ? c.svc->kernel32_export("CloseHandle") : 0;
    const auto child_error = [&](bool write_status) {
        c.mem.set_errno(kEchild);
        c.mem.set_doserrno(6);  // ERROR_INVALID_HANDLE
        if (write_status && status != 0) (void)m.write_u32(status, 0xFFFFFFFFu);
        m.set_return(~u64{0});
    };
    if (process == 0 || wait == 0 || exit_code == 0 || !c.mem.has_guest_caller()) {
        child_error(true);
        return;
    }
    const GuestAddr cell = c.mem.crt_malloc(8);
    if (cell == 0) { child_error(!msvcrt); return; }
    // Not a process handle: GetExitCodeProcess refuses it before any wait.
    { const u64 a[2] = {process, cell};
      if ((c.mem.call_guest(exit_code, a, 2) & 0xFFFFFFFFu) == 0) {
          c.mem.crt_free(cell);
          child_error(!msvcrt);
          return;
      } }
    { const u64 a[2] = {process, INFINITE_WAIT}; (void)c.mem.call_guest(wait, a, 2); }
    { const u64 a[2] = {process, cell}; (void)c.mem.call_guest(exit_code, a, 2); }
    const u32 code = m.read_u32(cell).value_or(0);
    c.mem.crt_free(cell);
    if (status != 0) (void)m.write_u32(status, code);
    if (close != 0) { const u64 a[1] = {process}; (void)c.mem.call_guest(close, a, 1); }
    m.set_return(m.cpu_is_64bit() ? process : (process & 0xFFFFFFFFu));
}

/// One-time loud report that no command interpreter can be run.
void report_no_interpreter(const char* api) {
    static bool logged = false;
    if (logged) return;
    logged = true;
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED msvcrt!%s: no command interpreter "
                         "(%%COMSPEC%% / cmd.exe) exists in this capsule\n", api);
}

// int system(const char* command), int _wsystem(const wchar_t* command)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/system-wsystem
// UCRT exec/system.cpp and msvcrt_staples_probe system_* rows (x86 = x64):
//  * NULL: COMSPEC unset -> 0 with errno untouched; set -> 1 when that file
//    exists, else 0 with errno ENOENT;
//  * otherwise _spawnve(_P_WAIT, COMSPEC, {COMSPEC, "/c", command}) and its
//    result (the interpreter's exit code: "exit 300" -> 300, "exit -2" ->
//    -2) with errno restored; when that fails with ENOENT or EACCES (or
//    COMSPEC is unset), _spawnvpe(_P_WAIT, "cmd.exe", {"cmd.exe", "/c",
//    command}) searching the current directory and PATH; no interpreter at
//    all: -1, ENOENT.
template <bool Wide>
void msvcrt_system_form(Marshaler& m, CrtSpawnCtx& c) {
    const GuestAddr command_ptr = m.arg_ptr(0);
    std::optional<std::string> comspec = c.env.value("COMSPEC");
    if (comspec && comspec->empty()) comspec.reset();
    if (command_ptr == 0) {
        if (!comspec) { m.set_return(0); return; }
        if (c.vfs.stat(*comspec).is_ok()) { m.set_return(1); return; }
        c.mem.set_errno(kEnoent);
        m.set_return(0);
        return;
    }
    const std::string command = read_str(m, command_ptr, Wide).value_or("");
    const u32 saved = c.mem.get_errno();
    SpawnRequest r;
    r.mode = P_WAIT;
    if (comspec) {
        r.name = *comspec;
        r.argv = {*comspec, "/c", command};
        c.mem.set_errno(0);
        const SpawnResult result = spawn_run(m, c, r);
        if (!result) return;
        if (*result != ~u64{0} && static_cast<u32>(*result) != 0xFFFFFFFFu) {
            c.mem.set_errno(saved);
            m.set_return(*result);
            return;
        }
        const u32 error = c.mem.get_errno();
        if (error != kEnoent && error != kEacces) {
            m.set_return(*result);
            return;
        }
        c.mem.set_errno(saved);
    }
    r.name = std::string("cmd.exe");
    r.argv = {"cmd.exe", "/c", command};
    r.search_path = true;
    const SpawnResult result = spawn_run(m, c, r);
    if (!result) return;
    if (static_cast<u32>(*result) == 0xFFFFFFFFu && c.mem.get_errno() == kEnoent) {
        report_no_interpreter("system");
    }
    m.set_return(*result);
}

constexpr ExportRow<CrtSpawnCtx> kCrtSpawnExports[] = {
    row<CrtSpawnCtx, msvcrt_spawn_form<0>>("_execl", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<1>>("_execle", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<2>>("_execlp", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<3>>("_execlpe", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<4>>("_execv", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<5>>("_execve", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<6>>("_execvp", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<7>>("_execvpe", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<8>>("_spawnl", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<9>>("_spawnle", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<10>>("_spawnlp", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<11>>("_spawnlpe", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<12>>("_spawnv", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<13>>("_spawnve", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<14>>("_spawnvp", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<15>>("_spawnvpe", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<16>>("_wexecl", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<17>>("_wexecle", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<18>>("_wexeclp", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<19>>("_wexeclpe", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<20>>("_wexecv", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<21>>("_wexecve", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<22>>("_wexecvp", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<23>>("_wexecvpe", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<24>>("_wspawnl", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<25>>("_wspawnle", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<26>>("_wspawnlp", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<27>>("_wspawnlpe", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<28>>("_wspawnv", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<29>>("_wspawnve", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<30>>("_wspawnvp", 0, 0),
    row<CrtSpawnCtx, msvcrt_spawn_form<31>>("_wspawnvpe", 0, 0),
    row<CrtSpawnCtx, msvcrt_cwait>("_cwait", 0, 0),
    row<CrtSpawnCtx, msvcrt_system_form<false>>("system", 0, 0),
    row<CrtSpawnCtx, msvcrt_system_form<true>>("_wsystem", 0, 0),
};

}  // namespace

DllExports create_crt_spawn_thunks(CrtMemoryManager& mem, CrtEnvironmentManager& env,
                                   capsule::Vfs& vfs, CrtSpawnServices services) {
    DllExports exports;
    auto svc = std::make_shared<CrtSpawnServices>(std::move(services));
    append_rows(exports, kCrtSpawnExports,
                std::make_shared<CrtSpawnCtx>(CrtSpawnCtx{mem, env, vfs, std::move(svc)}));
    return exports;
}

} // namespace vitreo::winapi::msvcrt
