// SPDX-License-Identifier: LGPL-2.1-only

/// @file ntdll_system_services.hpp
/// @brief Which ntdll exports are system services, and their Nt/Zw names.
///
/// Windows ntdll exports every system service twice, as NtXxx and ZwXxx, and
/// both names identify one stub (tools/oracle_probe/ntdll_service_layout_probe:
/// every one of the 490 x64 and 510 WoW64 Zw* exports has an Nt* twin at the
/// same RVA). Every Nt* export is a service except the few that have no Zw*
/// twin and no service stub: NtGetTickCount, NtCurrentTeb (x86), and the
/// NtdllDefWindowProc_* / NtdllDialogWndProc_* window procedures.
///
/// Guests that resolve system calls themselves depend on the pairing: they
/// collect the Zw* exports, sort them by address and take the rank as the
/// service number (SysWhispers2, FreshyCalls), so a service published under
/// only its Nt* name is invisible to them, and every service after it is
/// numbered wrongly.

#pragma once

#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline ntdll {

/// True when @p name is an ntdll system service (an NtXxx or ZwXxx export
/// with a service stub), false for every other ntdll export.
[[nodiscard]] inline bool is_ntdll_system_service(std::string_view name) {
    if (name.size() <= 2) return false;
    if (name.starts_with("Zw")) return true;
    if (!name.starts_with("Nt")) return false;
    return name != "NtGetTickCount" && name != "NtCurrentTeb" &&
           !name.starts_with("Ntdll");
}

/// Publish every Windows 11 system service ntdll does not implement yet, so
/// the export table holds one stub per service, contiguous and in service
/// order like Windows' (zwsort/knowndll checks: 490 Zw* exports whose address
/// rank equals their number). Without the full set, a guest that numbers
/// services by Zw* rank (SysWhispers2, protectors reading \KnownDlls\ntdll)
/// gets the wrong number for every service after the first gap. A call to
/// one of these fails with STATUS_NOT_IMPLEMENTED and one UNIMPLEMENTED
/// line; its 32-bit stub pops the bytes Windows' WoW64 stub pops
/// (ntdll_wow64_service_args_probe). Call before add_ntdll_service_twins.
inline void add_unimplemented_ntdll_services(DllExports& exports) {
    static constexpr std::pair<std::string_view, u16> kServices[] = {
#include "winapi/system/ntdll/ntdll_service_stack_bytes.inc"
    };
    std::unordered_set<std::string> present;
    for (const auto& entry : exports.entries) {
        if (entry.name.starts_with("Zw")) present.insert("Nt" + entry.name.substr(2));
        else present.insert(entry.name);
    }
    for (const auto& [name, stack_bytes] : kServices) {
        if (present.contains(std::string(name))) continue;
        auto reported = std::make_shared<std::atomic<bool>>(false);
        exports.entries.push_back(ExportEntry{
            std::string(name), 0,
            [name, reported](Marshaler& m) {
                if (!reported->exchange(true)) {
                    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!%.*s\n",
                                 static_cast<int>(name.size()), name.data());
                }
                m.set_return(0xC0000002u);  // STATUS_NOT_IMPLEMENTED
            },
            stack_bytes});
    }
}

/// Publish the missing half of every system service's Nt/Zw pair: the twin
/// is the same export (handler, stdcall bytes, in-chain class) under the
/// other name, name-only like the rest of Vitreo's ntdll. A name registered
/// twice resolves to its last entry (ThunkRegistry::register_dll), so that
/// is the entry its twin copies.
inline void add_ntdll_service_twins(DllExports& exports) {
    std::unordered_map<std::string, usize> kept;
    for (usize i = 0; i < exports.entries.size(); ++i) {
        kept[exports.entries[i].name] = i;
    }
    std::vector<ExportEntry> twins;
    for (usize i = 0; i < exports.entries.size(); ++i) {
        const ExportEntry& entry = exports.entries[i];
        if (kept[entry.name] != i || entry.internal ||
            !is_ntdll_system_service(entry.name)) {
            continue;
        }
        std::string twin =
            (entry.name.starts_with("Nt") ? "Zw" : "Nt") + entry.name.substr(2);
        if (kept.contains(twin)) continue;
        ExportEntry copy = entry;
        copy.name = std::move(twin);
        copy.ordinal = 0;
        twins.push_back(std::move(copy));
    }
    for (auto& twin : twins) exports.entries.push_back(std::move(twin));
}

}  // namespace vitreo::winapi::ntdll
