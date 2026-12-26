// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file rundll32.hpp
/// @brief rundll32.exe, the Windows program that calls a DLL export of the
///        form `void CALLBACK Entry(HWND, HINSTANCE, LPSTR|LPWSTR, int)`.
///
/// Contract: Learn "rundll32" (`rundll32 <DLLname>,<entrypoint> <optional
/// arguments>`) and tools/oracle_probe/rundll32 (both bitnesses, measured on
/// winoracle):
///   * the command line after the program token: leading whitespace, then
///     the DLL (a quoted run, or up to a comma or whitespace), then any run of
///     spaces, tabs and commas, then the entry point (up to whitespace), then
///     whitespace, and the rest verbatim (trailing whitespace kept) is the
///     argument. No DLL or no entry point: exit 0, nothing loaded, no UI;
///   * entry "Name" is looked up as "NameW" (called with a wide argument),
///     then "NameA", then "Name" (both called with an ANSI argument), so an
///     explicit "NameW" is found by its last lookup and gets ANSI; "#n" is an
///     ordinal (ANSI);
///   * the call gets a hidden top-level window of class "RunDLL" (empty
///     title, WS_EX_TOOLWINDOW, made on the calling thread), the rundll32
///     executable's own instance handle (not the DLL's) and SW_SHOWDEFAULT
///     (10) whatever the STARTUPINFO asked;
///   * the exit code is 0 whatever the entry returns (an ExitProcess inside
///     it ends the process with its own code);
///   * a DLL that does not load and is a PE image of the other machine is
///     handed to the other rundll32.exe (SysWOW64 from 64-bit, the native
///     System32 from 32-bit), started with this process's whole command line
///     verbatim; this one waits for it and exits 0 whatever the child's
///     exit code;
///   * otherwise a DLL that does not load shows the message box "RunDLL"
///     with "There was a problem starting <dll>\n\n<system message>", and a
///     missing entry point "Error in <dll>\nMissing entry: <entry>"; the
///     process ends with exit 0 once the box is closed. The box has an icon;
///     which stock icon was not read back (MB_ICONERROR assumed).
///
/// The program logic is here; the process it runs in supplies the guest
/// operations through Rundll32Host.

#include <vitreo/common.hpp>

#include <optional>
#include <string>

namespace vitreo::winapi::sysprog {

/// The parsed rundll32 command line.
struct Rundll32Command {
    std::u16string dll;
    std::u16string entry;
    std::u16string args;
};

/// Parse GetCommandLineW() (program token included); nullopt when no DLL or
/// no entry point is named.
[[nodiscard]] std::optional<Rundll32Command> parse_rundll32_command_line(const std::u16string& command_line);

class Rundll32Host {
public:
    virtual ~Rundll32Host() = default;
    /// LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH); 0 on
    /// failure, with the thread's last error in @p error.
    virtual u64 load_library(const std::u16string& path, u32& error) = 0;
    virtual void free_library(u64 module) = 0;
    /// GetProcAddress by name (ANSI, as the entry text converts in CP_ACP).
    virtual u64 get_proc_address(u64 module, const std::u16string& name) = 0;
    /// GetProcAddress by ordinal.
    virtual u64 get_proc_ordinal(u64 module, u16 ordinal) = 0;
    /// GetModuleHandleW(NULL).
    virtual u64 own_instance() = 0;
    /// The hidden "RunDLL" window, or 0.
    virtual u64 create_window(u64 instance) = 0;
    virtual void destroy_window(u64 hwnd) = 0;
    /// Call the entry point; @p wide picks LPWSTR or a CP_ACP LPSTR argument.
    virtual void call_entry(u64 entry, u64 hwnd, u64 instance, const std::u16string& args, bool wide,
                            i32 show) = 0;
    /// MessageBoxW(NULL, text, caption, MB_OK | @p icon).
    virtual void message_box(const std::u16string& text, const std::u16string& caption, u32 icon) = 0;
    /// FormatMessageW(FROM_SYSTEM | ARGUMENT_ARRAY) of @p code with %1 =
    /// @p insert; empty when the system has no text for it.
    virtual std::u16string system_message(u32 code, const std::u16string& insert) = 0;
    [[nodiscard]] virtual bool is_64bit() const = 0;
    /// IMAGE_FILE_HEADER.Machine of the PE image at @p path, or 0.
    virtual u16 image_machine(const std::u16string& path) = 0;
    /// Run the other bitness's rundll32.exe with @p command_line as its
    /// lpCommandLine and wait for it: its exit code, or nullopt when it could
    /// not be started.
    virtual std::optional<u32> run_other_rundll32(const std::u16string& command_line) = 0;
};

/// MessageBox icon of rundll32's error boxes (the measured dialog's icon).
extern const u32 kRundll32ErrorIcon;

/// Run rundll32 for @p command_line (GetCommandLineW). Returns the exit code.
[[nodiscard]] u32 run_rundll32(const std::u16string& command_line, Rundll32Host& host);

}  // namespace vitreo::winapi::sysprog
