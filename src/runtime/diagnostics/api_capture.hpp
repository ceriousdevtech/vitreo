// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file api_capture.hpp
/// @brief Compatibility capture of selected API calls with the values they
///        hand back, so two processes' views of the machine can be diffed.
///
/// Part of the compatibility captures (winapi/system/ntdll/io/compat_capture.hpp):
/// on when this process captures and the setting `apis` and/or `apis_hash`
/// lists API names (comma-separated, case-insensitive, matched on the export
/// name after any "module!"; a trailing '*' matches a prefix: "BCrypt*").
///
/// Each matching call becomes one line in <name>.<pid>.apis.log: the name,
/// the caller (module+rva), ten arguments, the return value, GetLastError,
/// and for pointer arguments what they held:
///  * `apis`: string arguments as text, and the bytes an API wrote back
///    (sized from the API's length argument where it is known, else the
///    first `api_bytes` bytes, default 64) as hex;
///  * `apis_hash`: lengths and FNV-1a 64 hashes of the input and output
///    buffers instead of their bytes (crypto inputs/outputs: comparable
///    across processes without writing any of them out).
/// With `cpuid = 1`, every distinct CPUID answer is written once to
/// <name>.<pid>.cpuid.log with the processor it was answered on.
///
/// Enabling the capture routes every crossing of the process through the full
/// thunk path, so nothing that matches is served by a direct entry unseen.

#include <vitreo/common.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace vitreo {
class GuestMemory;
namespace cpu { struct CpuState; }
}

namespace vitreo::diagnostics {

/// True when this process records API calls (after capture::configure).
[[nodiscard]] bool api_capture_enabled();

/// Whether @p name ("kernel32!GetVolumeInformationW" or a bare export name)
/// is selected by the comma-separated @p list (exposed for tests).
[[nodiscard]] bool api_capture_list_matches(std::string_view list, std::string_view name);

/// FNV-1a 64 (exposed for tests).
[[nodiscard]] u64 api_capture_fnv64(const u8* data, usize len);

/// One call in flight; a value type kept on the dispatcher's stack.
struct ApiCaptureCall {
    bool active{false};
    bool hash_only{false};
    std::string name;
    std::string caller;
    u64 args[10]{};
    std::string pre;  ///< input buffers / strings, formatted before the call
    bool pipe{false};       ///< a pipe-capture call (pipe log, see compat_capture.hpp)
    std::string pipe_pre;   ///< its handles/labels, formatted before the call
};

/// The pipe-capture side of a call: when @p name is a pipe, wait or
/// completion-port API whose object belongs to a captured pipe (or a
/// CreateNamedPipe/CreateFile of a captured name), fills call.pipe/pipe_pre
/// and returns true; the `enter` line of a blocking call is written here.
bool api_capture_pipe_begin(ApiCaptureCall& call, std::string_view name, const u64* args,
                            bool is_64bit, GuestMemory& memory);
/// The result line of a pipe-capture call; notes and forgets pipe objects.
/// Returns the line (also written to the pipe log), for tests.
std::string api_capture_pipe_end(ApiCaptureCall& call, u64 ret, u32 last_error, bool is_64bit,
                                 GuestMemory& memory);

/// Start a call: selects it, reads the arguments (x64 or x86 ABI) and the
/// input buffers. @p caller names the return address ("app.exe+0x1234").
void api_capture_begin(ApiCaptureCall& call, std::string_view name,
                       const cpu::CpuState& cpu, GuestMemory& memory,
                       std::string caller);

/// Finish a call: return value, last error, output buffers; writes the line.
void api_capture_end(ApiCaptureCall& call, const cpu::CpuState& cpu,
                     GuestMemory& memory, u32 last_error);

/// Format the buffers of a finished call (exposed for tests: no CPU needed).
/// @p args the ten arguments, @p ret the return value.
[[nodiscard]] std::string api_capture_format_outputs(std::string_view name, const u64* args,
                                                     u64 ret, bool hash_only, bool is_64bit,
                                                     GuestMemory& memory);
[[nodiscard]] std::string api_capture_format_inputs(std::string_view name, const u64* args,
                                                    bool hash_only, bool is_64bit,
                                                    GuestMemory& memory);

/// Install the CPUID observer when `cpuid` is set (called by the runtime).
void api_capture_install_cpuid_observer();

} // namespace vitreo::diagnostics
