// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <optional>

/// @file nt_debug_services.hpp
/// @brief NtOpenSection, NtSetInformationProcess, NtCreateDebugObject,
/// NtRaiseHardError and the process state they share with
/// NtQueryInformationProcess / NtSetInformationThread.
///
/// Contract: tools/oracle_probe/nt_debug_services_probe.c and its Windows
/// recordings (x64 and WoW64). Learn documents the parameters of
/// ZwOpenSection and NtQueryInformationProcess and no statuses.

#include <vitreo/types.hpp>

#include <functional>
#include "winapi/fwd.hpp"

namespace vitreo::winapi {
class HandleTable;
}  // namespace vitreo::winapi

namespace vitreo::winapi::inline ntdll {

class NtdllExtManager;

void impl_NtOpenSection(Marshaler& m, NtdllExtManager& mgr);
void impl_NtSetInformationProcess(Marshaler& m, NtdllExtManager& mgr);
void impl_NtCreateDebugObject(Marshaler& m, NtdllExtManager& mgr);
void impl_NtRaiseHardError(Marshaler& m, NtdllExtManager& mgr);

/// The status of NtSetInformationThread for @p info_class when it is called
/// with no buffer (NULL, 0): the recorded per-class table, or
/// STATUS_INVALID_INFO_CLASS past its end.
[[nodiscard]] u32 set_thread_no_buffer_status(u32 info_class, bool is_64bit);

/// Which object the NtSetInformationThread handle names.
enum class SetThreadHandleKind : u8 { WrongType = 0, Invalid = 1, Thread = 2 };

/// NtSetInformationThread's status as measured on Windows 11
/// (set_information_thread_probe): class, length, NULL-buffer and handle-type
/// checks in Windows' order. Returns std::nullopt when the outcome depends on
/// the buffer contents or the operation itself (Windows would act on the
/// request), which the caller must implement or fail loudly.
[[nodiscard]] std::optional<u32> set_thread_measured_status(
    u32 info_class, u32 length, bool null_buffer, bool zero_buffer,
    SetThreadHandleKind kind, bool is_64bit);

/// NtQueryInformationProcess for ProcessDebugPort (7),
/// ProcessDebugObjectHandle (30) and ProcessDebugFlags (31). Returns false
/// when @p info_class is none of them.
[[nodiscard]] bool query_process_debug_class(Marshaler& m, u32 info_class);

/// NtQueryInformationProcess for ProcessDefaultHardErrorMode (12). Returns
/// false when @p info_class is not that class.
[[nodiscard]] bool query_process_hard_error_mode(Marshaler& m, u32 info_class);

/// Number of open DebugObject handles in @p handles: the DebugObject type's
/// object and handle totals as NtQueryObject reports them.
[[nodiscard]] u32 debug_object_handle_count(const HandleTable& handles);

/// Where the process hard-error mode (SetErrorMode's value) lives. The native
/// ProcessDefaultHardErrorMode is that value with bit 0 inverted.
struct HardErrorModeHooks {
    std::function<u32()> process_mode;          ///< SetErrorMode's process value
    std::function<void(u32)> set_process_mode;
    std::function<u32()> thread_mode;           ///< the calling thread's effective mode
};
void set_hard_error_mode_hooks(HardErrorModeHooks hooks);

/// Where the process affinity mask (SetProcessAffinityMask's value) lives.
struct ProcessAffinityHooks {
    /// The system affinity mask as the calling guest sees it.
    std::function<u64(Marshaler&)> system_mask;
    /// False when the mask is empty or leaves the system mask.
    std::function<bool(Marshaler&, u64)> set_process_mask;
    /// The process affinity mask: the system mask until it is narrowed.
    std::function<u64(Marshaler&)> process_mask;
    /// The process priority class (GetPriorityClass' value).
    std::function<u32()> priority_class;
};
void set_process_affinity_hooks(ProcessAffinityHooks hooks);
/// The process affinity mask as the calling guest sees it (0 before the
/// hooks are installed).
[[nodiscard]] u64 process_affinity_mask(Marshaler& m);
/// The system affinity mask as the calling guest sees it (0 likewise).
[[nodiscard]] u64 system_affinity_mask(Marshaler& m);
/// The current process' priority class (NORMAL_PRIORITY_CLASS before the
/// hooks are installed).
[[nodiscard]] u32 process_priority_class();
}  // namespace vitreo::winapi::ntdll
