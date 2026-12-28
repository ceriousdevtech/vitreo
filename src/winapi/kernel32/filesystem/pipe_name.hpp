// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file pipe_name.hpp
/// @brief Which local pipe a Win32 name addresses.
///
/// CreateNamedPipe and CreateFile take a pipe's name through the Win32 path
/// rules ('/' for '\', any case, "." and "..", trailing periods and spaces;
/// none of them behind "\\?\"). WaitNamedPipe splits "\\server\pipe\name"
/// itself and applies none of them to the name. Every spelling was measured on
/// Windows 11 with tools/oracle_probe/pipe_name_forms_probe.c (x64 and x86
/// answer alike).

#include <vitreo/common.hpp>

#include <optional>
#include <string>
#include <string_view>

namespace vitreo::winapi::inline kernel32 {

/// A path in any spelling of the device namespace ("//./x", "\\.\\x\.\y") as
/// "\\.\x\y" or "\\?\x\y"; "\\?\..." and "\??\..." are literal and come back
/// as "\\?\...". nullopt when @p path is not a device path.
[[nodiscard]] std::optional<std::string> canonical_device_path(std::string_view path);

/// "\\.\pipe\name" for the pipe CreateFile reaches under @p path, or nullopt
/// when the path names no pipe. Case is kept; pipe names compare without it.
/// A pipe reached as "\\localhost\pipe\name" keeps that name for its file:
/// @p network then receives the whole network path.
[[nodiscard]] std::optional<std::string> pipe_path(std::string_view path,
                                                   std::string* network = nullptr);

/// Whether @p path is "\\server\pipe\..." of a server other than this machine.
/// There is no redirector here, so such a server is never found.
[[nodiscard]] bool is_pipe_of_another_machine(std::string_view path);

/// pipe_path for CreateNamedPipe: only the local device can hold a new pipe.
/// On failure @p error is what CreateNamedPipe reports.
[[nodiscard]] std::optional<std::string> new_pipe_path(std::string_view path, u32& error);

/// The same for WaitNamedPipe, with its error on failure.
[[nodiscard]] std::optional<std::string> waited_pipe_path(std::string_view path, u32& error);

} // namespace vitreo::winapi::kernel32
