// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file batch_command_line.hpp
/// @brief How CreateProcess runs a .bat / .cmd file through the interpreter.
///
/// Learn CreateProcessW: "To run a batch file, you must start the command
/// interpreter". Windows also accepts the batch file itself, as
/// lpApplicationName or as the module token of lpCommandLine, and then starts
/// %ComSpec% in its place. Measured on Windows 11 (x86 = x64,
/// tools/oracle_probe/batch_process_probe.c, tests/oracle_data/
/// batch_process_probe{32,64}.expected "cp" rows):
///  * the new process is %ComSpec% of the caller's environment (a relative
///    value is a path from the current directory; a value naming no file:
///    ERROR_FILE_NOT_FOUND; unset: the system directory's cmd.exe), and the
///    PROCESS_INFORMATION describes it;
///  * its command line is the ComSpec value (quoted when it holds a space or
///    tab) + " /c " + a tail:
///      - lpCommandLine non-empty, lpApplicationName given: lpCommandLine
///        verbatim (even when its first token names another program);
///      - lpCommandLine non-empty, lpApplicationName NULL: lpCommandLine with
///        an unquoted module name that holds whitespace put in quotes; then,
///        when the result starts with a quote, the whole tail is quoted once
///        more ("C:\t.bat" a -> ""C:\t.bat" a");
///      - lpCommandLine NULL or empty: lpApplicationName as given, quoted;
///  * the batch file is found like any module (the search order and no .exe
///    appended to a name that has an extension; "t" does not find t.bat), and
///    its extension is compared case-insensitively.

#include <string>
#include <string_view>

namespace vitreo::winapi::inline kernel32 {

/// True when the final component of @p path ends in .bat or .cmd.
[[nodiscard]] inline bool is_batch_file_name(std::string_view path) {
    const auto slash = path.find_last_of("\\/");
    const std::string_view name =
        slash == std::string_view::npos ? path : path.substr(slash + 1);
    if (name.size() < 4) return false;
    std::string ext(name.substr(name.size() - 4));
    for (char& c : ext) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return ext == ".bat" || ext == ".cmd";
}

/// The command line the interpreter receives.
/// @param comspec           the interpreter path as the token will show it
/// @param application_name  lpApplicationName as given ("" when NULL)
/// @param command_line      lpCommandLine as given ("" when NULL)
/// @param module_token      when lpApplicationName is NULL: the module name
///                          the search took from lpCommandLine (unquoted)
[[nodiscard]] inline std::string batch_interpreter_command_line(
    std::string_view comspec, bool application_name_given,
    std::string_view application_name, std::string_view command_line,
    std::string_view module_token) {
    std::string out;
    if (comspec.find_first_of(" \t") != std::string_view::npos) {
        out.append("\"").append(comspec).append("\"");
    } else {
        out.append(comspec);
    }
    out.append(" /c ");
    if (command_line.empty()) {
        out.append("\"").append(application_name).append("\"");
        return out;
    }
    if (application_name_given) {
        out.append(command_line);
        return out;
    }
    std::string tail(command_line);
    if (tail.front() != '"' &&
        module_token.find_first_of(" \t") != std::string_view::npos &&
        tail.starts_with(module_token)) {
        tail = "\"" + std::string(module_token) + "\"" +
               tail.substr(module_token.size());
    }
    if (tail.front() == '"') tail = "\"" + tail + "\"";
    out.append(tail);
    return out;
}

} // namespace vitreo::winapi::kernel32
