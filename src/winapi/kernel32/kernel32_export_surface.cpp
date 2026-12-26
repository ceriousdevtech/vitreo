/// @file kernel32_export_surface.cpp
/// @brief kernel32.dll's guest-visible export names (see the header).

#include "winapi/kernel32/kernel32_export_surface.hpp"

#include <string>
#include <vector>
#include <unordered_set>

namespace vitreo::winapi::inline kernel32 {

namespace {

constexpr const char* kKernel32X64[] = {
#include "winapi/kernel32/kernel32_export_names_x64.inc"
};
constexpr const char* kKernel32X86[] = {
#include "winapi/kernel32/kernel32_export_names_x86.inc"
};

constexpr std::string_view kVitreoPrivatePrefix = "__vitreo_";

}  // namespace

std::span<const char* const> windows_kernel32_export_names(bool is64) {
    if (is64) return kKernel32X64;
    return kKernel32X86;
}

usize hide_names_windows_kernel32_lacks(DllExports& k32, bool is64) {
    const auto names = windows_kernel32_export_names(is64);
    const std::unordered_set<std::string_view> windows(names.begin(), names.end());
    usize hidden = 0;
    for (ExportEntry& e : k32.entries) {
        if (e.internal) continue;
        if (std::string_view(e.name).starts_with(kVitreoPrivatePrefix)) continue;
        if (windows.contains(e.name)) continue;
        e.internal = true;
        ++hidden;
    }
    // A forwarder is an export-directory entry too: one Windows' kernel32
    // lacks is dropped (it has no implementation of its own to keep).
    std::erase_if(k32.forwarders, [&](const ExportForwarder& f) {
        if (windows.contains(f.name)) return false;
        ++hidden;
        return true;
    });
    return hidden;
}

}  // namespace vitreo::winapi::inline kernel32
