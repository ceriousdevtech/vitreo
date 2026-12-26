// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file cmd_host.hpp
/// @brief The guest operations cmd.exe performs, one Windows API each.
///
/// cmd.exe (cmd.hpp) is host code that runs in its own guest process; every
/// effect it has on the guest goes through this interface, whose process
/// implementation (app/cli/commands/dll_registry_cmd.cpp) calls the guest-
/// visible kernel32 / advapi32 / user32 export named on each member. Child
/// processes, redirection and the console therefore behave exactly as for
/// any guest program. Every member that can fail reports the Win32 error
/// GetLastError gave (0 on success).

#include <vitreo/common.hpp>

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::winapi::sysprog::cmd {

using Str = std::u16string;
using Handle = u64;

inline constexpr Handle kInvalidHandle = ~Handle{0};

/// WIN32_FIND_DATAW, the fields cmd.exe uses.
struct FindData {
    u32 attributes = 0;
    u64 creation = 0;     ///< FILETIME (UTC)
    u64 last_access = 0;
    u64 last_write = 0;
    u64 size = 0;
    Str name;
    Str short_name;       ///< cAlternateFileName (empty when the name is 8.3)
};

/// SYSTEMTIME.
struct SystemTime {
    u16 year = 0, month = 0, day_of_week = 0, day = 0, hour = 0, minute = 0, second = 0, milliseconds = 0;
};

/// CONSOLE_SCREEN_BUFFER_INFO, the fields cmd.exe uses.
struct ConsoleInfo {
    i16 width = 0, height = 0;     ///< dwSize
    i16 cursor_x = 0, cursor_y = 0;
    u16 attributes = 0;
    i16 window_top = 0, window_bottom = 0;
};

/// What CreateProcessW is given.
struct ProcessRequest {
    Str application;              ///< lpApplicationName (empty = NULL)
    Str command_line;             ///< lpCommandLine
    Str directory;                ///< lpCurrentDirectory (empty = NULL)
    Str title;                    ///< STARTUPINFOW.lpTitle (empty = NULL)
    u32 creation_flags = 0;
    u16 show_window = 0;
    bool use_show_window = false; ///< STARTF_USESHOWWINDOW
    bool inherit_handles = true;
};

/// What ShellExecuteExW is given (SEE_MASK_NOCLOSEPROCESS).
struct ShellRequest {
    Str file;
    Str parameters;
    Str directory;
    int show = 1;                 ///< SW_SHOWNORMAL
};

/// The process implementation of cmd.exe's guest operations.
class CmdHost {
public:
    virtual ~CmdHost() = default;

    [[nodiscard]] virtual bool is_64bit() const = 0;
    /// GetCommandLineW.
    virtual Str command_line() = 0;
    /// GetModuleFileNameW(NULL).
    virtual Str module_path() = 0;
    /// GetLastError after the most recent failing member.
    virtual u32 last_error() = 0;

    // -- standard handles and the console -----------------------------------
    /// GetStdHandle(STD_INPUT/OUTPUT/ERROR_HANDLE) for 0/1/2.
    virtual Handle std_handle(int which) = 0;
    /// SetStdHandle.
    virtual void set_std_handle(int which, Handle handle) = 0;
    /// GetConsoleMode succeeds on @p handle.
    virtual bool is_console(Handle handle) = 0;
    /// GetFileType.
    virtual u32 file_type(Handle handle) = 0;
    /// GetConsoleOutputCP / GetConsoleCP.
    virtual u32 console_output_cp() = 0;
    virtual u32 console_input_cp() = 0;
    /// WriteConsoleW.
    virtual bool write_console(Handle handle, const Str& text) = 0;
    /// ReadConsoleW of one line (line input + echo as the console has them);
    /// nullopt at end of input.
    virtual std::optional<Str> read_console_line(Handle handle) = 0;
    /// The next key from the console (ReadConsoleInputW key-down with a
    /// character, or any key-down); false when there is no console input.
    virtual bool read_console_key(Handle handle) = 0;
    /// FlushConsoleInputBuffer.
    virtual void flush_console_input(Handle handle) = 0;
    /// GetConsoleScreenBufferInfo.
    virtual std::optional<ConsoleInfo> console_info(Handle handle) = 0;
    /// FillConsoleOutputCharacterW + FillConsoleOutputAttribute over the
    /// whole buffer, then SetConsoleCursorPosition(0,0) (CLS).
    virtual bool clear_console(Handle handle, u16 attributes) = 0;
    /// FillConsoleOutputAttribute over the whole buffer + SetConsoleTextAttribute.
    virtual bool set_console_colors(Handle handle, u16 attributes) = 0;
    /// SetConsoleTitleW.
    virtual bool set_console_title(const Str& title) = 0;
    /// GetConsoleTitleW.
    virtual Str console_title() = 0;

    // -- handles and byte I/O ------------------------------------------------
    /// CreateFileW with an inheritable SECURITY_ATTRIBUTES when @p inherit.
    virtual Handle create_file(const Str& path, u32 access, u32 share, u32 disposition, u32 flags, bool inherit) = 0;
    /// ReadFile; false with last_error() on failure (ERROR_BROKEN_PIPE at the
    /// end of a pipe), true with @p got = 0 at end of file.
    virtual bool read_file(Handle handle, std::vector<u8>& buffer, u32 max, u32& got) = 0;
    /// WriteFile of all of @p bytes.
    virtual bool write_file(Handle handle, const u8* bytes, usize size) = 0;
    /// SetFilePointerEx(FILE_END).
    virtual bool seek_end(Handle handle) = 0;
    /// SetFilePointerEx(FILE_BEGIN, offset).
    virtual bool seek(Handle handle, u64 offset) = 0;
    /// GetFileSizeEx.
    virtual std::optional<u64> file_size(Handle handle) = 0;
    /// CloseHandle.
    virtual void close_handle(Handle handle) = 0;
    /// DuplicateHandle within this process (same access).
    virtual Handle duplicate_handle(Handle handle, bool inherit) = 0;
    /// CreatePipe with inheritable ends.
    virtual bool create_pipe(Handle& read, Handle& write) = 0;
    /// SetHandleInformation(HANDLE_FLAG_INHERIT).
    virtual void set_inherit(Handle handle, bool inherit) = 0;

    // -- code pages ----------------------------------------------------------
    /// WideCharToMultiByte(cp, 0, ...).
    virtual std::vector<u8> encode(u32 cp, const Str& text) = 0;
    /// MultiByteToWideChar(cp, 0, ...).
    virtual Str decode(u32 cp, const u8* bytes, usize size) = 0;

    // -- file system ----------------------------------------------------------
    /// FindFirstFileW / FindNextFileW / FindClose over @p pattern; nullopt
    /// with last_error() when FindFirstFileW fails.
    virtual std::optional<std::vector<FindData>> find_files(const Str& pattern) = 0;
    /// GetFileAttributesW (INVALID_FILE_ATTRIBUTES = 0xFFFFFFFF).
    virtual u32 file_attributes(const Str& path) = 0;
    /// GetFullPathNameW; empty on failure.
    virtual Str full_path(const Str& path) = 0;
    /// GetShortPathNameW / GetLongPathNameW; empty on failure.
    virtual Str short_path(const Str& path) = 0;
    virtual Str long_path(const Str& path) = 0;
    /// GetCurrentDirectoryW / SetCurrentDirectoryW.
    virtual Str current_directory() = 0;
    virtual bool set_current_directory(const Str& path) = 0;
    virtual bool create_directory(const Str& path) = 0;
    virtual bool remove_directory(const Str& path) = 0;
    virtual bool delete_file(const Str& path) = 0;
    /// MoveFileExW.
    virtual bool move_file(const Str& from, const Str& to, u32 flags) = 0;
    /// CopyFileW(from, to, FALSE).
    virtual bool copy_file(const Str& from, const Str& to) = 0;
    /// SetFileAttributesW.
    virtual bool set_file_attributes(const Str& path, u32 attributes) = 0;
    /// CreateHardLinkW / CreateSymbolicLinkW.
    virtual bool create_hard_link(const Str& link, const Str& target) = 0;
    virtual bool create_symbolic_link(const Str& link, const Str& target, u32 flags) = 0;
    /// A directory junction: DeviceIoControl(FSCTL_SET_REPARSE_POINT) with an
    /// IO_REPARSE_TAG_MOUNT_POINT buffer on @p link (an existing empty
    /// directory opened with FILE_FLAG_BACKUP_SEMANTICS |
    /// FILE_FLAG_OPEN_REPARSE_POINT).
    virtual bool set_junction(const Str& link, const Str& target) = 0;
    /// GetVolumeInformationW(root): label and serial number.
    virtual bool volume_information(const Str& root, Str& label, u32& serial) = 0;
    /// GetDiskFreeSpaceExW (caller's free bytes).
    virtual std::optional<u64> free_bytes(const Str& path) = 0;
    /// GetDriveTypeW.
    virtual u32 drive_type(const Str& root) = 0;

    // -- environment ------------------------------------------------------------
    /// GetEnvironmentVariableW; nullopt when not defined.
    virtual std::optional<Str> get_env(const Str& name) = 0;
    /// SetEnvironmentVariableW (nullopt deletes).
    virtual bool set_env(const Str& name, const std::optional<Str>& value) = 0;
    /// GetEnvironmentStringsW, as NAME=VALUE entries in block order.
    virtual std::vector<Str> environment() = 0;

    // -- processes ----------------------------------------------------------------
    /// CreateProcessW; the process handle (thread handle closed), or 0 with
    /// last_error().
    virtual Handle create_process(const ProcessRequest& request, u32& process_id) = 0;
    /// ShellExecuteExW; the process handle when one was started (0 when the
    /// verb ran without a process), nullopt with last_error() on failure.
    virtual std::optional<Handle> shell_execute(const ShellRequest& request) = 0;
    /// WaitForSingleObject(INFINITE).
    virtual void wait(Handle handle) = 0;
    /// GetExitCodeProcess.
    virtual u32 exit_code(Handle handle) = 0;
    /// The IMAGE_OPTIONAL_HEADER.Subsystem of the PE image at @p path, 0 when
    /// it is not one (CreateFileW + ReadFile of its headers).
    virtual u16 image_subsystem(const Str& path) = 0;

    // -- registry -------------------------------------------------------------------
    /// RegOpenKeyExW(root, subkey) + RegQueryValueExW of a REG_SZ /
    /// REG_EXPAND_SZ / REG_DWORD value (a DWORD as its decimal text);
    /// nullopt when absent. @p root is a predefined HKEY value.
    virtual std::optional<Str> reg_query(u64 root, const Str& subkey, const Str& value, u32* type = nullptr) = 0;
    /// RegCreateKeyExW + RegSetValueExW(REG_SZ) of @p value's default value;
    /// the Win32 error (0 on success).
    virtual u32 reg_set_default(u64 root, const Str& subkey, const Str& value) = 0;
    /// RegDeleteKeyW; the Win32 error.
    virtual u32 reg_delete_key(u64 root, const Str& subkey) = 0;
    /// RegEnumKeyExW of every subkey name of @p subkey.
    virtual std::vector<Str> reg_subkeys(u64 root, const Str& subkey) = 0;

    // -- time and locale ------------------------------------------------------------
    /// GetLocalTime.
    virtual SystemTime local_time() = 0;
    /// SetLocalTime; false with last_error().
    virtual bool set_local_time(const SystemTime& time) = 0;
    /// FileTimeToLocalFileTime + FileTimeToSystemTime.
    virtual SystemTime file_time_to_local(u64 file_time) = 0;
    /// GetLocaleInfoW(LOCALE_USER_DEFAULT, type).
    virtual Str locale_info(u32 type) = 0;
    /// CompareStringW(LOCALE_USER_DEFAULT, flags, a, b) - 2 (-1, 0, 1).
    virtual int compare_string(const Str& a, const Str& b, bool ignore_case) = 0;
    /// FormatMessageW(FROM_SYSTEM | IGNORE_INSERTS) of @p error; empty when
    /// there is no message.
    virtual Str system_message(u32 error) = 0;
    /// RtlGetVersion major, minor, build.
    virtual void os_version(u32& major, u32& minor, u32& build) = 0;
    /// Sleep.
    virtual void sleep(u32 ms) = 0;
    /// GetTickCount64 (seeds %RANDOM%).
    virtual u64 tick_count() = 0;
};

}  // namespace vitreo::winapi::sysprog::cmd
