// SPDX-License-Identifier: LGPL-2.1-only

/// @file win32u.cpp
/// @brief win32u.dll export publication.
///
/// Vitreo implements USER and GDI in its user32 and gdi32, not behind the
/// win32k service table, so no win32u service has an implementation yet.
/// Publishing the exports lets a guest load the DLL and read its stubs, as
/// it can on Windows; calling one fails and names itself once.

#include "win32u.hpp"

#include "win32u_system_services.hpp"
#include "winapi/core/marshaler.hpp"

#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_set>

namespace vitreo::winapi::inline win32u {
namespace {

constexpr u32 STATUS_NOT_IMPLEMENTED = 0xC0000002u;

void report_unimplemented(std::string_view name) {
    static std::mutex mutex;
    static std::unordered_set<std::string_view> reported;
    {
        std::lock_guard lock(mutex);
        if (!reported.insert(name).second) return;
    }
    std::fprintf(stderr,
                 "[vitreo] UNIMPLEMENTED win32u.dll!%.*s: no win32k service "
                 "behind this export\n",
                 static_cast<int>(name.size()), name.data());
}

}  // namespace

u32 win32u_unimplemented_result(std::string_view name) {
    // D3DKMT (d3dkmthk.h: every D3DKMT function returns NTSTATUS; gdi32's
    // D3DKMTxxx is win32u's NtGdiDdDDIxxx) and the composition, DXGK, input
    // and other kernel-object families, which are not USER or GDI calls.
    if (name.starts_with("NtGdiDdDDI")) return STATUS_NOT_IMPLEMENTED;
    if (name.starts_with("NtUser") || name.starts_with("NtGdi") ||
        name.starts_with("ABI_") || name.starts_with("_ABI_")) {
        return 0;
    }
    return STATUS_NOT_IMPLEMENTED;
}

DllExports create_win32u_thunks(bool guest_is_64bit) {
    DllExports exports;
    for (const Win32uExport& entry : win32u_exports()) {
        const Win32uExportKind kind = entry.kind(guest_is_64bit);
        if (kind != Win32uExportKind::Stub && kind != Win32uExportKind::Code) {
            continue;
        }
        // An x86 export whose argument bytes the probe does not give cannot
        // return to its caller with a balanced stack; it stays unpublished.
        if (!guest_is_64bit && entry.x86_stdcall_bytes < 0) continue;
        // In .text on Windows, but a table by its name, not a function.
        if (entry.name == "gDispatchTableValues") continue;
        const std::string_view name = entry.name;
        const u32 result = win32u_unimplemented_result(name);
        exports.entries.push_back(ExportEntry{
            std::string(name), 0,
            [name, result](Marshaler& m) {
                report_unimplemented(name);
                m.set_return(result);
            },
            static_cast<u16>(guest_is_64bit ? 0 : entry.x86_stdcall_bytes)});
    }
    return exports;
}

}  // namespace vitreo::winapi::win32u
