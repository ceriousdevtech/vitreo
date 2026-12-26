// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file cmd.hpp
/// @brief cmd.exe, the Windows command interpreter, as a runtime system
///        program (ntdll/loader/system_programs.hpp).
///
/// Contract: Microsoft Learn "Windows Commands" (cmd and each built-in's
/// page, "Command shell overview", "Using batch parameters") plus the
/// behaviour measured with the real cmd.exe on Windows 11 26200 by
/// tools/oracle_probe/cmd (expected outputs in tests/oracle_data/cmd). Every
/// guest effect goes through CmdHost.

#include "winapi/system/sysprog/cmd/cmd_host.hpp"

namespace vitreo::winapi::sysprog::cmd {

/// Run cmd.exe for this process (its command line is host.command_line()).
/// Returns the process exit code.
[[nodiscard]] u32 run_cmd(CmdHost& host);

}  // namespace vitreo::winapi::sysprog::cmd
