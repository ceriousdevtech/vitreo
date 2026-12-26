// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file nt_thread_information.hpp
/// @brief NtQueryInformationThread(ThreadBasicInformation) and
/// NtSetInformationThread(ThreadAffinityMask).
///
/// Contract: tools/oracle_probe/thread_basic_info_probe.c and its Windows
/// recordings (x64 and WoW64). Learn names the class and documents neither
/// its layout nor its statuses; the dynamic priority is Learn "Scheduling
/// Priorities".

#include <vitreo/types.hpp>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline ntdll {

class NtdllExtManager;

void query_thread_basic_information(Marshaler& m, NtdllExtManager& mgr);

/// Whether thread @p handle has I/O pending (ThreadIsIoPending, class 16):
/// the NTSTATUS of the handle check -- STATUS_INVALID_HANDLE,
/// STATUS_OBJECT_TYPE_MISMATCH, or STATUS_ACCESS_DENIED without
/// THREAD_QUERY_INFORMATION -- and on success @p pending is 0 or 1.
/// Contract: tools/oracle_probe/thread_io_pending_probe.c (x86 = x64).
[[nodiscard]] u32 thread_io_pending_status(NtdllExtManager& mgr, u64 handle, bool is_64bit,
                                           u32& pending);
/// NtQueryInformationThread(ThreadIsIoPending): a ULONG, length exactly 4.
void query_thread_is_io_pending(Marshaler& m, NtdllExtManager& mgr);

/// NtSetInformationThread(ThreadAffinityMask). Contract:
/// tools/oracle_probe/nt_debug_services_probe.c "setthread affinity".
void set_thread_affinity_information(Marshaler& m, NtdllExtManager& mgr);
}  // namespace vitreo::winapi::ntdll
