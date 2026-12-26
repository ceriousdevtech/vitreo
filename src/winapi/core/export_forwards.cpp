/// @file export_forwards.cpp
/// @brief The export forwarding table and apply_export_forwards.

#include "winapi/core/export_forwards.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vitreo::winapi {

namespace {

/// kernel32 exports that Windows forwards to ntdll (dumpbin /exports
/// kernel32.dll: "X (forwarded to NTDLL.Y)"). A forwarder is one function
/// under two names: a guest resolving ntdll!Y directly must reach the same
/// code as one calling kernel32!X. Vitreo's implementation is kernel32's, so
/// the rows publish it in ntdll.
struct Kernel32NtdllForwarder {
    const char* kernel32;
    const char* ntdll;
    bool x64;
    bool x86;
};
constexpr Kernel32NtdllForwarder kKernel32NtdllForwarders[] = {
#include "winapi/kernel32/kernel32_ntdll_forwarders.inc"
};

/// kernelbase.dll's export names, generated from the real DLL
/// (tools/gen_windows_export_names.py). On Windows 10+ KernelBase holds the
/// implementations that kernel32 -- and parts of advapi32, user32 and
/// shlwapi -- forward to, and code resolves them there directly:
/// GetProcAddress(GetModuleHandle("kernelbase.dll"), "LoadLibraryExW").
/// KernelBase publishes the entry of whichever of those DLLs registers the
/// name first.
constexpr const char* kKernelbaseNames[] = {
#include "winapi/kernel32/kernelbase_export_names.inc"
};

/// kernel32 exports the registry API too (41 Reg* names, the same on x64 and
/// WoW64: kernel32_reg_exports_probe), and a program may bind RegOpenKeyExA
/// and friends there instead of to advapi32. They are advapi32's
/// implementations under kernel32's name.
constexpr const char* kKernel32RegistryNames[] = {
#include "winapi/kernel32/kernel32_registry_export_names.inc"
};

/// The CRT functions crtdll.dll publishes: msvcrt's implementations, from
/// crtdll's own instance of the table msvcrt.dll is built from.
constexpr const char* kCrtdllNames[] = {
    "_CIpow", "_ftol", "_fullpath", "_purecall", "_stricmp",
    "_strnicmp", "_strupr", "_vsnprintf", "memmove", "qsort",
    "setlocale", "strncmp", "strpbrk", "strstr", "strtol", "strtoul",
    "toupper", "vsprintf", "wcslen", "wcstombs",
};

Bits bits_of(bool x64, bool x86) {
    if (x64 && x86) return Bits::Both;
    return x64 ? Bits::X64 : Bits::X86;
}

std::vector<ExportForwardRow> build_rows() {
    std::vector<ExportForwardRow> rows;
    for (const auto& f : kKernel32NtdllForwarders) {
        if (!f.x64 && !f.x86) continue;
        rows.push_back({"ntdll.dll", f.ntdll, "kernel32.dll", f.kernel32,
                        bits_of(f.x64, f.x86), ForwardKind::Alias});
    }
    // RestoreLastError (ntdll RtlRestoreLastWin32Error) is SetLastError's
    // contract (k32_ntdll_forwarder_probe restore_last_error): the same
    // entry under a second name.
    rows.push_back({"kernel32.dll", "RestoreLastError", "kernel32.dll", "SetLastError",
                    Bits::Both, ForwardKind::Alias});
    for (const char* name : kKernelbaseNames) {
        rows.push_back({"kernelbase.dll", name, kAnyForwardDll, name, Bits::Both,
                        ForwardKind::Alias});
    }
    for (const char* name : kKernel32RegistryNames) {
        rows.push_back({"kernel32.dll", name, "advapi32.dll", name, Bits::Both,
                        ForwardKind::Alias});
    }
    // The UCRT publishes an `_o_<name>` alias for most of its exports through
    // api-ms-win-crt-private-l1-1-0.dll. They are not separate functions:
    // MSVC's import library redirects to them so a statically linked CRT and
    // the DLL CRT can coexist in one process, and each behaves exactly like
    // the export it is named after. Generated from the table, the aliases
    // cannot drift from the functions they mirror, and a guest that imports
    // `_o_malloc` gets malloc rather than the missing-export stub -- which on
    // x64 answers a 32-bit-shaped 0xFFFFFFFF that no caller recognises as a
    // failure. The alias is not published under the original's ordinal.
    rows.push_back({"ucrtbase.dll", "_o_*", "ucrtbase.dll", "*", Bits::Both,
                    ForwardKind::Alias});
    for (const char* name : kCrtdllNames) {
        rows.push_back({"crtdll.dll", name, "msvcrt.dll", name, Bits::Both,
                        ForwardKind::Alias});
    }
    return rows;
}

bool is_pattern(const ExportForwardRow& r) {
    return r.target_name == "*" && !r.name.empty() && r.name.back() == '*';
}

/// "NTDLL.RtlAllocateHeap": the form of a PE export forwarder.
std::string forwarder_target(std::string_view dll, std::string_view name) {
    std::string target(dll.substr(0, dll.rfind('.')));
    for (char& c : target) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    target += '.';
    target += name;
    return target;
}

/// One apply_export_forwards call: its rows, and what it has added so far.
class ForwardPass {
public:
    ForwardPass(DllExports& out, std::string_view from_dll, ForwardScan scan,
                std::optional<bool> is64)
        : out_(out), from_dll_(from_dll), scan_(scan), is64_(is64) {
        if (scan_.skip_present) {
            for (const auto& e : out_.entries) present_.insert(e.name);
        }
    }

    bool wants(const ExportForwardRow& r) const {
        if (!is64_.has_value()) return true;
        const Bits want = *is64_ ? Bits::X64 : Bits::X86;
        return (static_cast<u8>(r.bits) & static_cast<u8>(want)) != 0;
    }

    void publish(const ExportForwardRow& r, const ExportEntry& target, std::string name) {
        if (!is64_.has_value() && r.bits != Bits::Both) {
            std::fprintf(stderr,
                         "[vitreo] BUG apply_export_forwards: row %.*s!%.*s is "
                         "bitness-specific but no guest bitness was passed\n",
                         static_cast<int>(r.dll.size()), r.dll.data(),
                         static_cast<int>(name.size()), name.data());
            std::fflush(stderr);
            std::abort();
        }
        if (scan_.skip_present && !present_.insert(name).second) return;
        const u16 ordinal = scan_.keep_ordinal ? target.ordinal : u16{0};
        if (r.kind == ForwardKind::Forward) {
            const std::string_view dll = r.target_dll == kAnyForwardDll ? from_dll_ : r.target_dll;
            out_.forwarders.push_back({std::move(name), ordinal,
                                       forwarder_target(dll, target.name)});
            return;
        }
        ExportEntry copy = target;
        copy.name = std::move(name);
        copy.ordinal = ordinal;
        added_.push_back(std::move(copy));
    }

    void finish() {
        for (auto& e : added_) out_.entries.push_back(std::move(e));
    }

private:
    DllExports& out_;
    std::string_view from_dll_;
    ForwardScan scan_;
    std::optional<bool> is64_;
    std::unordered_set<std::string> present_;
    std::vector<ExportEntry> added_;
};

void scan_rows(ForwardPass& pass, const std::vector<const ExportForwardRow*>& rows,
               const DllExports& from) {
    std::unordered_map<std::string_view, usize> last;
    for (usize i = 0; i < from.entries.size(); ++i) {
        if (!from.entries[i].internal) last[from.entries[i].name] = i;
    }
    for (const ExportForwardRow* r : rows) {
        if (is_pattern(*r)) continue;
        const auto it = last.find(r->target_name);
        if (it == last.end()) continue;
        pass.publish(*r, from.entries[it->second], std::string(r->name));
    }
}

void scan_entries(ForwardPass& pass, const std::vector<const ExportForwardRow*>& rows,
                  const DllExports& from, const ForwardScan& scan) {
    std::unordered_map<std::string_view, std::vector<const ExportForwardRow*>> named;
    std::vector<const ExportForwardRow*> patterns;
    for (const ExportForwardRow* r : rows) {
        if (is_pattern(*r)) {
            patterns.push_back(r);
        } else {
            named[r->target_name].push_back(r);
        }
    }
    const auto considered = [&](const ExportEntry& e) {
        return scan.include_internal || !e.internal;
    };
    std::unordered_map<std::string_view, usize> last;
    if (scan.last_only) {
        for (usize i = 0; i < from.entries.size(); ++i) {
            if (considered(from.entries[i])) last[from.entries[i].name] = i;
        }
    }
    const usize count = from.entries.size();
    for (usize i = 0; i < count; ++i) {
        const ExportEntry& e = from.entries[i];
        if (!considered(e) || (scan.last_only && last[e.name] != i)) continue;
        if (const auto it = named.find(e.name); it != named.end()) {
            for (const ExportForwardRow* r : it->second) pass.publish(*r, e, std::string(r->name));
        }
        for (const ExportForwardRow* r : patterns) {
            const std::string_view prefix = r->name.substr(0, r->name.size() - 1);
            if (e.name.starts_with(prefix)) continue;
            pass.publish(*r, e, std::string(prefix) + e.name);
        }
    }
}

}  // namespace

std::span<const ExportForwardRow> export_forward_rows() {
    static const std::vector<ExportForwardRow> rows = build_rows();
    return rows;
}

void apply_export_forwards(DllExports& out, std::string_view dll,
                           const DllExports& from, std::string_view from_dll,
                           ForwardScan scan, std::optional<bool> is64) {
    ForwardPass pass(out, from_dll, scan, is64);
    std::vector<const ExportForwardRow*> rows;
    for (const ExportForwardRow& r : export_forward_rows()) {
        if (r.dll != dll || (r.target_dll != from_dll && r.target_dll != kAnyForwardDll)) {
            continue;
        }
        if (pass.wants(r)) rows.push_back(&r);
    }
    if (scan.order == ForwardScan::Order::Rows) {
        scan_rows(pass, rows, from);
    } else {
        scan_entries(pass, rows, from, scan);
    }
    pass.finish();
}

}  // namespace vitreo::winapi
