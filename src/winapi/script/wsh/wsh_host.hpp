#pragma once
/// @file wsh_host.hpp
/// @brief Windows Script Host (cscript.exe / wscript.exe) over Vitreo's
/// VBScript engine: the command line, the WScript object, the error report.
///
/// Contract: Microsoft Learn "Windows Script Host" (WScript object members,
/// cscript/wscript options), and cscript measurements on winoracle
/// (tools/oracle_probe/vbscript, tests/oracle_data/vbscript): an uncaught
/// error is "<script path>(<line>, <column>) <source>: <description>"
/// followed by a blank line on stderr, "(null)" for an empty source and the
/// system message of the HRESULT for an empty description; a compilation
/// error exits with 1, a runtime error with 0; WScript.Echo writes Boolean
/// as -1/0 and Null as "null".
///
/// Only VBScript files run (.vbs, //E:VBScript). JScript (.js) has no engine
/// in Vitreo: the host reports it the way cscript reports a missing engine.

#include "winapi/script/vbscript/vbs_engine.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::wsh {

/// What the script host needs from the process it runs in.
class WshHost {
public:
    virtual ~WshHost() = default;
    /// Write to standard output / error (the console's code page when it is
    /// a console, the OEM code page when redirected; cscript writes with
    /// WriteFile after WideCharToMultiByte(CP_OEMCP)).
    virtual void write_stdout(std::u16string_view text) = 0;
    virtual void write_stderr(std::u16string_view text) = 0;
    /// One line of standard input without its terminator; nullopt at end.
    virtual std::optional<std::u16string> read_stdin_line() = 0;
    [[nodiscard]] virtual bool stdin_at_end() = 0;
    /// The bytes of a script file; nullopt when it cannot be read.
    virtual std::optional<std::vector<u8>> read_file(const std::u16string& path) = 0;
    /// GetFullPathName.
    [[nodiscard]] virtual std::u16string full_path(const std::u16string& path) = 0;
    /// FormatMessage(FORMAT_MESSAGE_FROM_SYSTEM) of an HRESULT, "" if none.
    [[nodiscard]] virtual std::u16string system_message(vbscript::HRESULT h) = 0;
    /// The host's own executable path (WScript.FullName).
    [[nodiscard]] virtual std::u16string executable_path() = 0;
    virtual void sleep(u32 ms) = 0;
    /// The engine services (CreateObject through COM, MsgBox, locale).
    virtual vbscript::EngineHost& engine_host() = 0;
    /// Show text in a window (wscript's Echo and error report).
    virtual void message_window(const std::u16string& text, const std::u16string& title) = 0;
};

/// Decode a script file as cscript reads it: UTF-16LE after a BOM, else the
/// ANSI code page (a UTF-8 BOM is not recognised).
[[nodiscard]] std::u16string decode_script(const std::vector<u8>& bytes);

/// Run cscript (@p windowed false) or wscript (true) with the arguments
/// after the program name. Returns the process exit code.
u32 run_script_host(WshHost& host, const std::vector<std::u16string>& args, bool windowed);

}  // namespace vitreo::winapi::wsh
