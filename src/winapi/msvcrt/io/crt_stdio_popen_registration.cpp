// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_stdio_popen_registration.cpp
/// @brief _popen, _wpopen and _pclose.
///
/// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/popen-wpopen
///        https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/pclose
/// _popen "creates a pipe and asynchronously executes a spawned copy of the
/// command processor with the specified string command"; the stream reads
/// the child's standard output ("r") or writes its standard input ("w"),
/// 't' or 'b' choosing text or binary (default _fmode). _pclose "waits for a
/// new command processor and closes the stream on the associated pipe" and
/// returns "the exit status of the terminating command processor", as _cwait.
///
/// Measured with msvcrt.dll on Windows 11 (x86 = x64):
/// tools/oracle_probe/msvcrt_staples_probe.c (validation, interpreter lookup)
/// and tools/oracle_probe/batch_process_probe.c (the stream):
///  * NULL command or mode, or a mode that is not spaces, 'r' or 'w', spaces,
///    then nothing, 't' or 'b': NULL, EINVAL, then the invalid-parameter
///    handler; afterwards msvcrt.dll leaves errno 0 whatever happens;
///  * the interpreter is COMSPEC (cmd.exe when unset or empty), used as given
///    when that file exists, else looked up along PATH; none: NULL;
///  * the child's command line is "<COMSPEC value> /c <command>" (popen
///    cmdcmdline_r: "C:\WINDOWS\system32\cmd.exe /c echo ..."); its other
///    standard handles are the caller's (kinds: in_same=1 err_same=1), the
///    pipe end it gets is the only one inherited (the caller's end is not
///    inheritable and the child cannot see it: parent_end_flags 0,
///    parent_end_open=0);
///  * the stream is descriptor 3 in a fresh process, a pipe (fd_and_handle),
///    with the descriptor's translation (emit_*, sink_* rows), and refuses
///    the other direction (write_on_read: fputs -1, EBADF);
///  * _pclose returns the interpreter's exit code (exit 300 -> 300, exit -2
///    -> -2) with errno untouched; NULL: -1, EINVAL and the handler; a stream
///    _popen did not return: -1, EBADF.

#include "winapi/msvcrt/io/crt_stdio_registration_internal.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/kernel32/console/console.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "capsule/vfs/path_encoding.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/memory/guest_memory.hpp"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::crt_stdio_internal {

namespace {

constexpr u32 kEbadf = 9;
constexpr u32 kEchild = 10;
constexpr u32 kEinval = 22;
constexpr u32 kGenericRead = 0x80000000u;
constexpr u32 kGenericWrite = 0x40000000u;
constexpr u32 kStartfUseStdHandles = 0x00000100u;  // STARTF_USESTDHANDLES
constexpr u32 kInfinite = 0xFFFFFFFFu;

/// The mode's direction and translation, or nullopt for an invalid mode.
struct PopenMode { bool read; std::optional<bool> text; };
template <typename Unit>
std::optional<PopenMode> parse_mode(const std::basic_string<Unit>& mode) {
    usize i = 0;
    while (i < mode.size() && mode[i] == ' ') ++i;
    if (i >= mode.size() || (mode[i] != 'r' && mode[i] != 'w')) return std::nullopt;
    PopenMode out{mode[i] == 'r', std::nullopt};
    ++i;
    while (i < mode.size() && mode[i] == ' ') ++i;
    if (i < mode.size()) {
        if (mode[i] != 't' && mode[i] != 'b') return std::nullopt;
        out.text = mode[i] == 't';
    }
    return out;
}

/// The interpreter's path to run and the token its command line starts with.
struct Interpreter { std::string path; std::string token; };
std::optional<Interpreter> find_interpreter(StdioContext& c) {
    const auto& env = c.mgr.process_services().environment_value;
    std::optional<std::string> comspec = env ? env("COMSPEC") : std::nullopt;
    if (comspec && comspec->empty()) comspec.reset();
    const std::string token = comspec.value_or("cmd.exe");
    if (c.vfs.stat(token).is_ok()) return Interpreter{token, token};
    const std::string path = env ? env("PATH").value_or("") : std::string{};
    usize start = 0;
    while (start <= path.size()) {
        usize end = path.find(';', start);
        if (end == std::string::npos) end = path.size();
        std::string dir = path.substr(start, end - start);
        start = end + 1;
        if (dir.empty()) continue;
        if (dir.back() != '\\' && dir.back() != '/') dir += '\\';
        if (c.vfs.stat(dir + token).is_ok()) return Interpreter{dir + token, token};
    }
    return std::nullopt;
}

/// Close a HANDLE stream _popen made: its descriptor (and the pipe end),
/// its guest buffer and the FILE object.
void close_popen_stream(StdioContext& c, GuestAddr file_ptr) {
    auto it = stdio_arena().files.find(file_ptr);
    if (it == stdio_arena().files.end()) return;
    FileManager* files = c.mgr.file_manager();
    for (auto d = stdio_arena().descriptors.begin(); d != stdio_arena().descriptors.end();) {
        if (d->second.aliased_file != file_ptr) { ++d; continue; }
        if (d->second.os_handle != 0 && files != nullptr) (void)files->close_file(d->second.os_handle);
        d = stdio_arena().descriptors.erase(d);
    }
    if (it->second.guest_buffer != 0) c.memory_manager.crt_free(it->second.guest_buffer);
    stdio_arena().files.erase(it);
    c.memory_manager.crt_free(file_ptr);
}

/// _popen / _wpopen once the arguments are read (UTF-8 command).
void popen_run(Marshaler& m, StdioContext& c, const std::optional<std::string>& command,
               const std::optional<PopenMode>& mode, bool mode_given) {
    CrtMemoryManager& crt = c.memory_manager;
    if (!command || !mode_given || !mode) {
        crt.set_errno(kEinval);
        if (!crt.invalid_parameter()) return;
        m.set_return(0);
        return;
    }
    if (CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt) crt.set_errno(0);
    m.set_return(0);

    const std::optional<Interpreter> interpreter = find_interpreter(c);
    if (!interpreter) return;  // no command interpreter: NULL (staples nointerp_*)

    const auto& k32 = c.mgr.process_services().kernel32_export;
    const GuestAddr create = k32 ? k32("CreateProcessW") : 0;
    const GuestAddr close = k32 ? k32("CloseHandle") : 0;
    FileManager* files = c.mgr.file_manager();
    if (create == 0 || close == 0 || files == nullptr || !crt.has_guest_caller() ||
        !stdio_stream_slot_available()) {
        return;
    }

    // The pipe: the caller's end never inheritable, the child's end
    // inheritable for the CreateProcess only.
    Handle read_end = NULL_HANDLE, write_end = NULL_HANDLE;
    if (!files->create_anonymous_pipe(read_end, write_end, /*inheritable=*/false)) return;
    const Handle parent_end = mode->read ? read_end : write_end;
    const Handle child_end = mode->read ? write_end : read_end;
    (void)files->handle_table().set_flags(child_end, HandleFlags::Inherit, HandleFlags::Inherit);

    // The caller's descriptor over its end (_open_osfhandle with the mode's
    // translation and _O_NOINHERIT), then the stream over it (_fdopen).
    const u32 fmode = m.memory().read_u32(c.crt_data.fmode_addr()).value_or(0);
    const bool binary = mode->text ? !*mode->text : fmode == static_cast<u32>(O_BINARY_VALUE);
    const i32 fd = stdio_alloc_fd(c.mgr);
    if (fd < 0) {
        (void)files->close_file(read_end);
        (void)files->close_file(write_end);
        return;
    }
    LowIoFd entry;
    entry.handle = capsule::INVALID_FILE_HANDLE;
    entry.os_handle = parent_end;
    entry.kernel_io = true;
    entry.owns_handle = false;
    entry.text_mode = !binary;
    entry.translation_mode = binary ? O_BINARY_VALUE : O_TEXT_VALUE;
    entry.noinherit = true;
    entry.win32_access = mode->read ? kGenericRead : kGenericWrite;
    stdio_arena().descriptors[fd] = std::move(entry);
    stdio_bind_reused_standard(c.mgr, fd);

    const GuestAddr stream = stdio_allocate_stream_object(crt, m, c.file_layout);
    if (stream == 0) {
        stdio_arena().descriptors.erase(fd);
        (void)files->close_file(read_end);
        (void)files->close_file(write_end);
        return;
    }
    VfsFile file;
    file.layout = crt_stdio_buffer::layout_for(c.file_layout, m.cpu_is_64bit());
    file.raw_handle = capsule::INVALID_FILE_HANDLE;
    file.kernel_fd = fd;
    file.kernel_files = files;
    file.access = mode->read ? capsule::AccessMode::Read : capsule::AccessMode::Write;
    stdio_initialize_guest_binary_buffer(crt, m, stream, file);
    stdio_arena().files[stream] = std::move(file);
    stdio_arena().descriptors[fd].aliased_file = stream;

    // CreateProcessW(interpreter, "<token> /c <command>", NULL, NULL, TRUE,
    // 0, NULL, NULL, &si, &pi). STARTUPINFOW / PROCESS_INFORMATION as the
    // SDK lays them out (processthreadsapi.h): x64 104 / 24 bytes with
    // dwFlags at 60 and hStdInput/Output/Error at 80/88/96; x86 68 / 16
    // bytes with dwFlags at 44 and the handles at 56/60/64.
    const bool x64 = m.cpu_is_64bit();
    ConsoleManager* console = c.mgr.console_manager();
    const Handle std_in = mode->read ? (console ? console->std_slot(0) : NULL_HANDLE) : child_end;
    const Handle std_out = mode->read ? child_end : (console ? console->std_slot(1) : NULL_HANDLE);
    const Handle std_err = console ? console->std_slot(2) : NULL_HANDLE;
    const std::vector<u16> app16 = utf8_to_utf16(interpreter->path);
    const std::vector<u16> cmd16 = utf8_to_utf16(interpreter->token + " /c " + *command);
    const u64 si_size = x64 ? 104 : 68, pi_size = x64 ? 24 : 16;
    const u64 cmd_off = (app16.size() + 1) * 2;
    const u64 si_off = (cmd_off + (cmd16.size() + 1) * 2 + 15) & ~u64{15};
    const u64 pi_off = si_off + si_size;
    const GuestAddr scratch = crt.crt_malloc(pi_off + pi_size);
    bool started = false;
    u64 process = 0, thread = 0;
    if (scratch != 0) {
        for (usize i = 0; i < app16.size(); ++i) (void)m.write_u16(scratch + 2 * i, app16[i]);
        (void)m.write_u16(scratch + 2 * app16.size(), 0);
        for (usize i = 0; i < cmd16.size(); ++i) (void)m.write_u16(scratch + cmd_off + 2 * i, cmd16[i]);
        (void)m.write_u16(scratch + cmd_off + 2 * cmd16.size(), 0);
        for (u64 i = 0; i < si_size + pi_size; ++i) (void)m.write_u8(scratch + si_off + i, 0);
        (void)m.write_u32(scratch + si_off, static_cast<u32>(si_size));
        (void)m.write_u32(scratch + si_off + (x64 ? 60 : 44), kStartfUseStdHandles);
        const u64 handles = scratch + si_off + (x64 ? 80 : 56);
        const u64 step = x64 ? 8 : 4;
        const Handle std_handles[3] = {std_in, std_out, std_err};
        for (u64 i = 0; i < 3; ++i) {
            if (x64) (void)m.write_u64(handles + i * step, std_handles[i]);
            else (void)m.write_u32(handles + i * step, static_cast<u32>(std_handles[i]));
        }
        const u64 args[10] = {scratch, scratch + cmd_off, 0, 0, 1, 0, 0, 0,
                              scratch + si_off, scratch + pi_off};
        started = (stdio_host_call([&] { return crt.call_guest(create, args, 10); }) &
                   0xFFFFFFFFu) != 0;
        if (started) {
            process = x64 ? m.read_u64(scratch + pi_off).value_or(0)
                          : m.read_u32(scratch + pi_off).value_or(0);
            thread = x64 ? m.read_u64(scratch + pi_off + 8).value_or(0)
                         : m.read_u32(scratch + pi_off + 4).value_or(0);
        }
        crt.crt_free(scratch);
    }
    (void)files->close_file(child_end);
    if (!started) {
        close_popen_stream(c, stream);
        return;
    }
    { const u64 a[1] = {thread}; (void)stdio_host_call([&] { return crt.call_guest(close, a, 1); }); }
    stdio_arena().popen_processes[stream] = process;
    m.set_return(static_cast<u64>(stream));
}

// FILE* _popen(const char* command, const char* mode)
void crt_popen(Marshaler& m, StdioContext& c) {
    std::optional<std::string> command;
    if (const GuestAddr p = m.arg_ptr(0); p != 0) {
        auto s = m.read_ansi_string(p);
        if (s.is_ok()) command = capsule::ansi_to_utf8(s.value());
    }
    std::optional<PopenMode> mode;
    bool mode_given = false;
    if (const GuestAddr p = m.arg_ptr(1); p != 0) {
        auto s = m.read_ansi_string(p);
        if (s.is_ok()) { mode_given = true; mode = parse_mode(s.value()); }
    }
    popen_run(m, c, command, mode, mode_given);
}

// FILE* _wpopen(const wchar_t* command, const wchar_t* mode)
void crt_wpopen(Marshaler& m, StdioContext& c) {
    std::optional<std::string> command;
    if (const GuestAddr p = m.arg_ptr(0); p != 0) {
        auto s = m.read_wide_string(p);
        if (s.is_ok()) command = s.value();
    }
    std::optional<PopenMode> mode;
    bool mode_given = false;
    if (const GuestAddr p = m.arg_ptr(1); p != 0) {
        auto s = m.read_wide_string(p);
        if (s.is_ok()) { mode_given = true; mode = parse_mode(s.value()); }
    }
    popen_run(m, c, command, mode, mode_given);
}

// int _pclose(FILE* stream)
void crt_pclose(Marshaler& m, StdioContext& c) {
    CrtMemoryManager& crt = c.memory_manager;
    const GuestAddr stream = m.arg_ptr(0);
    if (stream == 0) {
        crt.set_errno(kEinval);
        if (!crt.invalid_parameter()) return;
        m.set_return(0xFFFFFFFFu);
        return;
    }
    auto entry = stdio_arena().popen_processes.find(stream);
    if (entry == stdio_arena().popen_processes.end()) {
        crt.set_errno(kEbadf);
        m.set_return(0xFFFFFFFFu);
        return;
    }
    const u64 process = entry->second;
    stdio_arena().popen_processes.erase(entry);
    // Closing the pipe first: a "w" child sees the end of its input.
    close_popen_stream(c, stream);

    const auto& k32 = c.mgr.process_services().kernel32_export;
    const GuestAddr wait = k32 ? k32("WaitForSingleObject") : 0;
    const GuestAddr exit_code = k32 ? k32("GetExitCodeProcess") : 0;
    const GuestAddr close = k32 ? k32("CloseHandle") : 0;
    const GuestAddr cell = crt.crt_malloc(8);
    bool ok = false;
    u32 code = 0;
    if (wait != 0 && exit_code != 0 && cell != 0 && crt.has_guest_caller()) {
        const u64 w[2] = {process, kInfinite};
        (void)stdio_host_call([&] { return crt.call_guest(wait, w, 2); });
        const u64 e[2] = {process, cell};
        ok = (stdio_host_call([&] { return crt.call_guest(exit_code, e, 2); }) & 0xFFFFFFFFu) != 0;
        code = m.read_u32(cell).value_or(0);
    }
    if (cell != 0) crt.crt_free(cell);
    if (close != 0) {
        const u64 a[1] = {process};
        (void)stdio_host_call([&] { return crt.call_guest(close, a, 1); });
    }
    if (!ok) {
        crt.set_errno(kEchild);
        m.set_return(0xFFFFFFFFu);
        return;
    }
    m.set_return(code);
}

// In registration order (thunk addresses follow it).
constexpr ExportRow<StdioContext> kStdioPopenExports[] = {
    row<StdioContext, crt_popen>("_popen", 0, 0),
    row<StdioContext, crt_wpopen>("_wpopen", 0, 0),
    row<StdioContext, crt_pclose>("_pclose", 0, 0),
};

}  // namespace

/// _popen, _wpopen and _pclose.
void add_crt_stdio_popen_exports(DllExports& exports, const StdioContext& ctx) {
    append_rows(exports, kStdioPopenExports, std::make_shared<StdioContext>(ctx));
}

}  // namespace vitreo::winapi::crt_stdio_internal
