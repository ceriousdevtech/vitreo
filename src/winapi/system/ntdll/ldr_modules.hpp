// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "winapi/fwd.hpp"

/// @file ldr_modules.hpp
/// @brief ntdll loader module natives: LdrGetDllHandle*, LdrAddRefDll,
///        LdrUnloadDll, LdrFindEntryForAddress, LdrEnumerateLoadedModules,
///        LdrDisableThreadCalloutsForDll, the Ldr DLL-directory family,
///        LdrGetDllPath / RtlReleasePath, LdrGetProcedureAddress*,
///        LdrQueryProcessModuleInformation and LdrLoadDll.
///
/// Contract: tests/oracle_data/ldr_modules_probe.c, measured on Windows 11
/// x64 and x86 (ldr_modules_probe.expected / .x86.expected); stdcall sizes
/// from the SDK x86 ntdll.lib (ldr_modules_stdcall.x86.expected).

namespace vitreo::winapi::inline ntdll {

class NtdllExtManager;

/// Append the name-only (ordinal 0) Ldr module exports. Called at the end of
/// append_loader_function_table_exports, so the ordinals of every existing
/// entry are unchanged.
void append_ldr_module_exports(NtdllExtManager& mgr, DllExports& exports);

/// NTSTATUS LdrLoadDll(PWSTR DllPath, PULONG DllCharacteristics,
///                     PUNICODE_STRING DllName, PVOID* DllHandle)
void ldr_load_dll(Marshaler& m, NtdllExtManager& mgr);

/// NTSTATUS LdrGetProcedureAddress(PVOID DllHandle, PANSI_STRING Name,
///                                 ULONG Ordinal, PVOID* Address)
/// (and the Ex / ForCaller forms, whose extra arguments it ignores).
void ldr_get_procedure_address(Marshaler& m, NtdllExtManager& mgr);
}  // namespace vitreo::winapi::ntdll
