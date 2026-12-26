// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file rtl_staples.hpp
/// @brief ntdll exports the Firefox/Thunderbird payload DLLs and Process
///        Explorer import (wine-staples program): last-error and QPC
///        accessors, RtlCompareMemory, RtlSleepConditionVariableSRW,
///        RtlDosPathNameToNtPathName_U_WithStatus, the splay-tree generic
///        table, the ALPC message-attribute buffer helpers, DbgPrompt,
///        RtlGetDeviceFamilyInfoEnum, RtlIsMultiSessionSku, the fast
///        activation-context frames, the query debug buffer and the WNF
///        subscription entry points.
///
/// Contract: the WDK pages on Learn where they exist (RtlCompareMemory, the
/// RtlXxxGenericTable family), winnt.h / ntstatus.h on winoracle, and every
/// result Learn leaves open measured by tools/oracle_probe/
/// ntdll_staples_probe.c (tests/oracle_data/ntdll_staples_probe{32,64}.expected).

#include "winapi/core/thunk_registry.hpp"

#include <vitreo/common.hpp>

#include <functional>
#include <string>

namespace vitreo::winapi::inline ntdll {

class NtdllExtManager;

/// What these exports need from outside ntdll.
struct RtlStaplesServices {
    /// The process current directory ("C:\dir", no trailing separator except
    /// at a root), as GetCurrentDirectoryW reports it.
    std::function<std::string()> current_directory;
    /// QueryPerformanceCounter's count (the guest QPC timebase).
    std::function<u64()> performance_counter;
    /// The activation-context stack the kernel32 ActCtx APIs keep: push a
    /// context (returns the frame's cookie), pop through a cookie, the active
    /// context with a reference added (0 when none is active), and release a
    /// reference (ReleaseActCtx).
    std::function<u32(u32 handle)> push_activation_context;
    std::function<void(u32 cookie)> pop_activation_context;
    std::function<u32()> capture_active_activation_context;
    std::function<void(u32 handle)> release_activation_context;
};

/// The exports of this family for the guest's bitness.
[[nodiscard]] DllExports make_rtl_staples_exports(NtdllExtManager& mgr,
                                                  RtlStaplesServices services);

}  // namespace vitreo::winapi::ntdll
