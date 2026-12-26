// SPDX-License-Identifier: LGPL-2.1-only

/// @file module_helpers.cpp
/// @brief Shared ModuleManager helpers promoted for multi-TU splits.

#include <cstring>
#include <limits>
#include <mutex>
#include "module_internal.hpp"
#include "winapi/core/host_code_layout.hpp"
#include "capsule/vfs/win32_full_path.hpp"
#include "winapi/common/synthetic_version_resource.hpp"
#include "winapi/system/ntdll/ntdll_system_services.hpp"
#include "winapi/system/win32u/win32u_system_services.hpp"
#include "winapi/system/ntdll/ntdll_switches.hpp"

#include "core/pe/loader/load_config.hpp"
#include "core/pe/loader/teb_setup.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <vitreo/diagnostics.hpp>

namespace vitreo::winapi::inline ntdll {

[[nodiscard]] bool module_diag_enabled() {
    static const bool enabled = switches::ntdll::module_diag.enabled();
    return enabled;
}

[[nodiscard]] bool looks_like_path(std::string_view s) {
    return s.find('\\') != std::string_view::npos ||
           s.find('/') != std::string_view::npos ||
           s.find(':') != std::string_view::npos;
}

[[nodiscard]] bool is_absolute_windows_path(std::string_view s) {
    // Drive-absolute (C:\...), UNC (\\server\share), or root-absolute (\foo).
    if (s.size() >= 2) {
        const unsigned char drive = static_cast<unsigned char>(s[0]);
        if (((drive >= 'A' && drive <= 'Z') || (drive >= 'a' && drive <= 'z')) &&
            s[1] == ':') {
            return true;
        }
        if (s[0] == '\\' && s[1] == '\\') {
            return true;
        }
    }
    return !s.empty() && (s[0] == '\\' || s[0] == '/');
}

[[nodiscard]] std::string normalize_path_key(std::string_view path) {
    // The loader names a module by its full path: "/", repeated separators,
    // "." / ".." (even through a missing directory) and trailing dots and
    // spaces all reach the module of the canonical spelling, x86 and x64
    // (tools/oracle_probe/loader_path_canon_probe.c, loader_path_canon_probe
    // {32,64}.expected). Drive-absolute and UNC paths do not depend on the
    // current directory; LoadLibrary canonicalizes the rest against it.
    const bool drive_absolute = path.size() >= 3 && path[1] == ':' &&
                                (path[2] == '\\' || path[2] == '/') &&
                                std::isalpha(static_cast<unsigned char>(path[0]));
    const bool unc = path.size() >= 2 && (path[0] == '\\' || path[0] == '/') &&
                     (path[1] == '\\' || path[1] == '/');
    std::string out(path);
    if (drive_absolute || unc) {
        if (auto full = capsule::win32_full_path(path, "C:\\")) out = std::move(full->path);
    }
    // Normalize slashes and lowercase for stable lookup.
    for (char& c : out) {
        if (c == '/') c = '\\';
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

[[nodiscard]] bool is_system_dll_path(std::string_view path) {
    // Conservative: only treat these well-known directories as "system".
    // This preserves the invariant that plugin DLLs under Temp must be PE-backed.
    std::string p = normalize_path_key(path);
    return p.rfind("c:\\windows\\system32\\", 0) == 0 ||
           p.rfind("c:\\windows\\syswow64\\", 0) == 0;
}

[[nodiscard]] std::string parent_windows_dir(std::string_view win_path) {
    // Strip trailing filename component from a Windows-style path.
    // Returns "" if there is no separator.
    auto last_sep = win_path.find_last_of("\\/");
    if (last_sep == std::string_view::npos) {
        return {};
    }
    return std::string(win_path.substr(0, last_sep));
}

namespace {

/// Little-endian writers over the bytes of a synthetic image.
struct SyntheticImageWriter {
    std::vector<Byte>& image;

    void put16(usize offset, u16 value) const {
        image[offset + 0] = static_cast<Byte>(value & 0xFFu);
        image[offset + 1] = static_cast<Byte>((value >> 8) & 0xFFu);
    }
    void put32(usize offset, u32 value) const {
        for (usize i = 0; i < 4; ++i) {
            image[offset + i] =
                static_cast<Byte>((value >> (i * 8)) & 0xFFu);
        }
    }
    void put64(usize offset, u64 value) const {
        for (usize i = 0; i < 8; ++i) {
            image[offset + i] =
                static_cast<Byte>((value >> (i * 8)) & 0xFFu);
        }
    }
    void put_string(usize offset, std::string_view value) const {
        std::copy(value.begin(), value.end(),
                  image.begin() + static_cast<std::ptrdiff_t>(offset));
        image[offset + value.size()] = 0;
    }
};

/// The inputs every phase of build_synthetic_pe_image reads.
struct SyntheticImageParams {
    GuestAddr image_base;
    bool is_64bit;
    usize image_size;
    usize resource_rva;
    usize optional_offset;
    const std::string& normalized_dll;
    ThunkRegistry& registry;
    bool register_aliases;
};

struct SyntheticExport {
    std::string name;
    u16 requested_ordinal{0};
    u16 ordinal{0};
    GuestAddr thunk{0};
    u16 stdcall_bytes{0};
    std::string forwarder{};
};

// WoW64 ntdll exports the variable Wow64Transition: the address every
// 32-bit system-service stub ends up jumping through
// (nt_debug_services_probe32.entry.expected). It is data in the image,
// not a thunk.
constexpr std::string_view kWow64Transition = "Wow64Transition";

[[nodiscard]] bool is_transition_variable(const SyntheticExport& entry) {
    return entry.thunk == 0 && entry.name == kWow64Transition;
}

/// Native system-service numbering of the exports (ntdll, win32u).
struct SyntheticServiceLayout {
    std::vector<std::optional<usize>> native_alias_target;
    std::vector<std::optional<u32>> service_number;
    u32 service_count{0};
    bool win32u_image{false};
    u32 service_base{0};
};

/// RVAs of the export directory, its tables and strings, and the stubs.
struct SyntheticExportLayout {
    u32 ordinal_base{0};
    u32 function_count{0};
    u32 export_rva{0};
    u32 functions_rva{0};
    u32 names_rva{0};
    u32 ordinals_rva{0};
    u32 dll_name_rva{0};
    std::vector<u32> name_rvas;
    std::vector<u32> forwarder_rvas;
    usize export_data_end{0};
    bool ntdll_image{false};
    usize service_stride{0};
    std::vector<usize> stub_rvas;
    /// x64 jump veneers only: the in-image pointer slot each one jumps
    /// through (0 for every other export).
    std::vector<usize> veneer_slot_rvas;
    usize gate_rva{0};
    usize transition_rva{0};
    usize stubs_end{0};
};

void write_synthetic_pe_headers(
    const SyntheticImageWriter& w,
    GuestAddr image_base,
    bool is_64bit,
    usize image_size,
    usize nt_offset,
    usize optional_offset,
    usize optional_size
) {
    // DOS header and NT signature.
    w.put16(0x00, 0x5A4D); // IMAGE_DOS_SIGNATURE ("MZ")
    w.put32(0x3C, static_cast<u32>(nt_offset));
    w.put32(nt_offset, 0x00004550); // IMAGE_NT_SIGNATURE ("PE\0\0")

    // IMAGE_FILE_HEADER: .edata, .text and .rsrc (the count is set below,
    // once it is known whether the export image left room for .rsrc).
    w.put16(nt_offset + 4, is_64bit ? 0x8664 : 0x014C);
    w.put16(nt_offset + 6, 2);
    w.put16(nt_offset + 20, static_cast<u16>(optional_size));
    w.put16(nt_offset + 22, is_64bit ? 0x2022 : 0x2102);

    // IMAGE_OPTIONAL_HEADER32/64.
    w.put16(optional_offset + 0x00, is_64bit ? 0x020B : 0x010B);
    w.put32(optional_offset + 0x10, 0);      // AddressOfEntryPoint
    w.put32(optional_offset + 0x14, 0x1000); // BaseOfCode
    if (is_64bit) {
        w.put64(optional_offset + 0x18, image_base);
    } else {
        w.put32(optional_offset + 0x18, 0x2000); // BaseOfData
        w.put32(optional_offset + 0x1C, static_cast<u32>(image_base));
    }
    w.put32(optional_offset + 0x20, 0x1000); // SectionAlignment
    w.put32(optional_offset + 0x24, 0x0200); // FileAlignment
    w.put16(optional_offset + 0x28, 6);      // MajorOperatingSystemVersion
    w.put16(optional_offset + 0x30, 6);      // MajorSubsystemVersion
    w.put32(optional_offset + 0x38, static_cast<u32>(image_size));
    w.put32(optional_offset + 0x3C, 0x1000); // SizeOfHeaders
    w.put16(optional_offset + 0x44, 3);      // IMAGE_SUBSYSTEM_WINDOWS_CUI
    w.put16(optional_offset + 0x46, 0x8160); // NX, ASLR, high entropy (x64)
    if (is_64bit) {
        w.put64(optional_offset + 0x48, 0x100000);
        w.put64(optional_offset + 0x50, 0x1000);
        w.put64(optional_offset + 0x58, 0x100000);
        w.put64(optional_offset + 0x60, 0x1000);
        w.put32(optional_offset + 0x6C, 16); // NumberOfRvaAndSizes
    } else {
        w.put32(optional_offset + 0x48, 0x100000);
        w.put32(optional_offset + 0x4C, 0x1000);
        w.put32(optional_offset + 0x50, 0x100000);
        w.put32(optional_offset + 0x54, 0x1000);
        w.put32(optional_offset + 0x5C, 16); // NumberOfRvaAndSizes
    }
}

/// The module's registered exports and forwarders, sorted by name.
[[nodiscard]] std::vector<SyntheticExport> collect_synthetic_exports(
    const ThunkRegistry& registry,
    const std::string& normalized_dll,
    bool is_64bit
) {
    std::vector<SyntheticExport> exports;
    for (const auto& info : registry.enumerate_exports(normalized_dll)) {
        if (info.dll_name != normalized_dll || info.function_name.empty()) {
            continue;
        }
        exports.push_back(SyntheticExport{
            info.function_name, info.ordinal, 0, info.thunk_address,
            info.stdcall_bytes});
    }
    for (auto& forwarder : registry.export_forwarders(normalized_dll)) {
        exports.push_back(SyntheticExport{
            std::move(forwarder.name), forwarder.ordinal, 0, 0, 0,
            std::move(forwarder.target)});
    }
    if (!is_64bit && normalized_dll == "ntdll.dll") {
        exports.push_back(SyntheticExport{std::string(kWow64Transition), 0, 0, 0, 0});
    }
    std::sort(
        exports.begin(), exports.end(),
        [](const SyntheticExport& lhs, const SyntheticExport& rhs) {
            return lhs.name < rhs.name;
        });
    return exports;
}

[[nodiscard]] SyntheticServiceLayout assign_synthetic_service_numbers(
    const std::vector<SyntheticExport>& exports,
    const std::string& normalized_dll,
    bool is_64bit
) {
    // Native x64 callers can issue SYSCALL without going through our veneer.
    // Use the Windows service ID in both the veneer and dispatch table,
    // preserving holes for services whose implementation is unavailable.
    static constexpr std::pair<std::string_view, u32> x64_services[] = {
#include "winapi/system/ntdll/ntdll_native_service_numbers.inc"
    };
    SyntheticServiceLayout services{
        std::vector<std::optional<usize>>(exports.size()),
        std::vector<std::optional<u32>>(exports.size())};
    auto& native_alias_target = services.native_alias_target;
    auto& service_number = services.service_number;
    u32& service_count = services.service_count;
    if (normalized_dll == "ntdll.dll") {
        std::unordered_map<std::string, usize> nt_by_suffix;
        for (usize i = 0; i < exports.size(); ++i) {
            const auto& entry = exports[i];
            if (!is_ntdll_system_service(entry.name) || !entry.forwarder.empty()) continue;
            if (entry.name.starts_with("Zw")) {
                const auto target = nt_by_suffix.find(entry.name.substr(2));
                if (target != nt_by_suffix.end() &&
                    exports[target->second].stdcall_bytes == entry.stdcall_bytes) {
                    native_alias_target[i] = target->second;
                    continue;
                }
            } else {
                nt_by_suffix.emplace(entry.name.substr(2), i);
            }
            if (!is_64bit) {
                service_number[i] = service_count++;
                continue;
            }
            const std::string name = "Nt" + entry.name.substr(2);
            const auto native = std::lower_bound(
                std::begin(x64_services), std::end(x64_services), name,
                [](const auto& service, std::string_view key) { return service.first < key; });
            if (native == std::end(x64_services) || native->first != name) continue;
            service_number[i] = native->second;
            service_count = std::max(service_count, native->second + 1);
        }
    }
    // win32u's services (win32u_service_layout_probe): one stub per export,
    // none shared, contiguous and numbered in address order from 0x1000 --
    // table index 1, the win32k table. As with ntdll, the rank is in name
    // order here; `service_number` stays the index into the table and the
    // stub loads `service_base` plus it.
    services.win32u_image = normalized_dll == "win32u.dll";
    services.service_base = services.win32u_image ? kWin32kServiceBase : 0u;
    if (services.win32u_image) {
        for (usize i = 0; i < exports.size(); ++i) {
            if (is_win32u_system_service(exports[i].name, is_64bit)) {
                service_number[i] = service_count++;
            }
        }
    }
    return services;
}

void assign_synthetic_ordinals(std::vector<SyntheticExport>& exports) {
    // Preserve unique, non-zero registered ordinals. Most Vitreo exports are
    // name-only (ordinal zero), so assign those the lowest unused ordinals.
    std::unordered_set<u16> used_ordinals;
    for (auto& entry : exports) {
        if (entry.requested_ordinal != 0 &&
            used_ordinals.insert(entry.requested_ordinal).second) {
            entry.ordinal = entry.requested_ordinal;
        }
    }
    u32 next_ordinal = 1;
    for (auto& entry : exports) {
        if (entry.ordinal != 0) continue;
        while (next_ordinal <= 0xFFFFu &&
               used_ordinals.contains(static_cast<u16>(next_ordinal))) {
            ++next_ordinal;
        }
        if (next_ordinal > 0xFFFFu) {
            exports.clear();
            break;
        }
        entry.ordinal = static_cast<u16>(next_ordinal);
        used_ordinals.insert(entry.ordinal);
        ++next_ordinal;
    }
}

#include "winapi/system/ntdll/rtl_init_unicode_string_guest.generated.inc"

std::span<const Byte> ntdll_export_code(bool ntdll_image, std::string_view name,
                                        bool is_64bit) {
    if (!ntdll_image || name != "RtlInitUnicodeString") return {};
    if (is_64bit) return kRtlInitUnicodeString64;
    return kRtlInitUnicodeString32;
}

/// Lays out the export directory and the stubs after it; sets `code_rva` to
/// the page the stubs start on.
[[nodiscard]] SyntheticExportLayout lay_out_synthetic_exports(
    const std::vector<SyntheticExport>& exports,
    const SyntheticServiceLayout& services,
    const std::string& normalized_dll,
    bool is_64bit,
    usize& code_rva
) {
    SyntheticExportLayout layout;
    const auto [min_it, max_it] = std::minmax_element(
        exports.begin(), exports.end(),
        [](const SyntheticExport& lhs, const SyntheticExport& rhs) {
            return lhs.ordinal < rhs.ordinal;
        });
    layout.ordinal_base = min_it->ordinal;
    layout.function_count =
        static_cast<u32>(max_it->ordinal) - layout.ordinal_base + 1;
    layout.export_rva = 0x1000;
    usize cursor = layout.export_rva + sizeof(pe::ExportDirectory);
    layout.functions_rva = static_cast<u32>(cursor);
    cursor += static_cast<usize>(layout.function_count) * sizeof(u32);
    layout.names_rva = static_cast<u32>(cursor);
    cursor += exports.size() * sizeof(u32);
    layout.ordinals_rva = static_cast<u32>(cursor);
    cursor += exports.size() * sizeof(u16);

    layout.dll_name_rva = static_cast<u32>(cursor);
    cursor += normalized_dll.size() + 1;
    auto& name_rvas = layout.name_rvas;
    name_rvas.reserve(exports.size());
    for (const auto& entry : exports) {
        name_rvas.push_back(static_cast<u32>(cursor));
        cursor += entry.name.size() + 1;
    }

    auto& forwarder_rvas = layout.forwarder_rvas;
    forwarder_rvas.assign(exports.size(), 0);
    for (usize i = 0; i < exports.size(); ++i) {
        if (exports[i].forwarder.empty()) continue;
        forwarder_rvas[i] = static_cast<u32>(cursor);
        cursor += exports[i].forwarder.size() + 1;
    }
    layout.export_data_end = cursor;
    // Export metadata is data, even though the native-service veneers
    // below are executable. Keep them on separate pages so native64's
    // instruction translation never decodes and mutates export strings.
    cursor = (cursor + 0xFFFu) & ~usize{0xFFFu};
    code_rva = cursor;
    // A sandbox may parse ntdll's PE exports directly and validate Nt*/Zw*
    // targets as x64 native-service entry points before replacing them in
    // the suspended child. Normal import and GetProcAddress resolution
    // still returns registered host-dispatch thunks; only these directly
    // parsed in-image veneers need the Windows-observable service-entry
    // shape.
    layout.ntdll_image = normalized_dll == "ntdll.dll";
    // Service stubs first, at Windows' strides (32 bytes x64, 16 bytes
    // WoW64, ntdll_service_layout_probe), in service-number order; then a
    // jump veneer for every other export. A Zw* twin shares its Nt* stub.
    layout.service_stride = is_64bit ? 32u : 16u;
    const usize service_stride = layout.service_stride;
    // An x64 jump veneer is 16 bytes, the alignment of Windows' own export
    // entry points (api_entry_bytes: kernel32!CreateFileA is `jmp qword ptr
    // [rip+rel32]` and int3 padding).
    const usize veneer_size = is_64bit ? 16u : 12u;
    auto& stub_rvas = layout.stub_rvas;
    stub_rvas.assign(exports.size(), 0);
    layout.veneer_slot_rvas.assign(exports.size(), 0);
    std::vector<usize> jump_veneers;
    usize veneer_cursor = cursor + services.service_count * service_stride;
    for (usize i = 0; i < exports.size(); ++i) {
        if (forwarder_rvas[i] != 0) continue;
        if (services.service_number[i].has_value()) {
            stub_rvas[i] = cursor + *services.service_number[i] * service_stride;
        } else if (!services.native_alias_target[i].has_value() &&
                   !is_transition_variable(exports[i])) {
            stub_rvas[i] = veneer_cursor;
            const auto code = ntdll_export_code(layout.ntdll_image, exports[i].name, is_64bit);
            const bool debug_breakpoint = layout.ntdll_image &&
                (exports[i].name == "DbgBreakPoint" || exports[i].name == "DbgUserBreakPoint");
            if (code.empty() && is_64bit && !debug_breakpoint) jump_veneers.push_back(i);
            veneer_cursor += code.empty() ? veneer_size : code.size();
        }
    }
    // The x64 veneers' pointer slots, after the last veneer: a module's own
    // table of jump targets, as an import address table is.
    if (!jump_veneers.empty()) {
        veneer_cursor = (veneer_cursor + 7u) & ~usize{7u};
        for (const usize i : jump_veneers) {
            layout.veneer_slot_rvas[i] = veneer_cursor;
            veneer_cursor += 8;
        }
    }
    // The WoW64 service gate of a 32-bit image: `jmp dword ptr
    // [transition]`, then the transition variable itself. Every service
    // stub calls the gate.
    if (!is_64bit && services.service_count != 0) {
        layout.gate_rva = (veneer_cursor + 15u) & ~usize{15u};
        layout.transition_rva = layout.gate_rva + 8;
        veneer_cursor = layout.gate_rva + 16;
    }
    for (usize i = 0; i < exports.size(); ++i) {
        if (is_transition_variable(exports[i])) {
            stub_rvas[i] = layout.transition_rva;
        }
    }
    for (usize i = 0; i < exports.size(); ++i) {
        if (services.native_alias_target[i].has_value()) {
            stub_rvas[i] = stub_rvas[*services.native_alias_target[i]];
        }
    }
    layout.stubs_end = veneer_cursor;
    return layout;
}

void write_synthetic_export_directory(
    const SyntheticImageWriter& w,
    const SyntheticExportLayout& layout,
    usize data_directory,
    usize export_count,
    const std::string& normalized_dll
) {
    w.put32(data_directory + 0, layout.export_rva);
    // Keep jump veneers outside the directory range. A function RVA
    // inside that range denotes a forwarded export on Windows.
    w.put32(data_directory + 4,
            static_cast<u32>(layout.export_data_end - layout.export_rva));

    pe::ExportDirectory directory{};
    directory.Name = layout.dll_name_rva;
    directory.Base = layout.ordinal_base;
    directory.NumberOfFunctions = layout.function_count;
    directory.NumberOfNames = static_cast<u32>(export_count);
    directory.AddressOfFunctions = layout.functions_rva;
    directory.AddressOfNames = layout.names_rva;
    directory.AddressOfNameOrdinals = layout.ordinals_rva;
    std::memcpy(
        w.image.data() + layout.export_rva, &directory, sizeof(directory));

    w.put_string(layout.dll_name_rva, normalized_dll);
}

void write_x64_service_stub(
    const SyntheticImageWriter& w,
    const SyntheticImageParams& p,
    const SyntheticExport& entry,
    u32 stub_rva,
    u32 number
) {
    auto& image = w.image;
    // Windows x64 ntdll service stub, all 32 bytes of it
    // (ntdll_service_layout_probe):
    //   mov r10, rcx
    //   mov eax, service_number
    //   test byte ptr [SharedUserData+0x308], 1
    //   jne  +3
    //   syscall
    //   ret
    //   int  2Eh
    //   ret
    //   nop dword ptr [rax+rax+0]
    // Direct PE parsers use this full shape to distinguish an
    // unmodified service entry from a detour. The trailing
    // `ret` sits at +0x17.
    image[stub_rva + 0] = 0x4C;
    image[stub_rva + 1] = 0x8B;
    image[stub_rva + 2] = 0xD1;
    image[stub_rva + 3] = 0xB8;
    w.put32(stub_rva + 4, number);
    image[stub_rva + 8] = 0xF6;
    image[stub_rva + 9] = 0x04;
    image[stub_rva + 10] = 0x25;
    w.put32(stub_rva + 11, 0x7FFE0308u);
    image[stub_rva + 15] = 0x01;
    image[stub_rva + 16] = 0x75;
    image[stub_rva + 17] = 0x03;
    image[stub_rva + 18] = 0x0F;
    image[stub_rva + 19] = 0x05;
    image[stub_rva + 20] = 0xC3;
    image[stub_rva + 21] = 0xCD;
    image[stub_rva + 22] = 0x2E;
    image[stub_rva + 23] = 0xC3;
    static constexpr Byte kNopDword[] = {
        0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
    std::copy(std::begin(kNopDword), std::end(kNopDword),
              image.begin() + static_cast<std::ptrdiff_t>(
                                  stub_rva + 24));
    // The `syscall` enters the service EAX names, as it does
    // on Windows, wherever it is reached from: a guest may
    // jump to it with its own number (an indirect syscall).
    // A decoding backend dispatches it by EAX. native64 runs
    // these bytes on the real CPU, where a `syscall` is a
    // silent no-op, so on that host
    // KUSER_SHARED_DATA.SystemCall selects `int 2Eh`, which
    // traps and is dispatched from the fault path by this
    // stub's address.
    if (p.register_aliases && !p.registry.register_dispatch_alias(
            p.image_base + stub_rva + 21,
            entry.thunk)) {
        std::fprintf(
            stderr,
            "[module] failed to register int-2E service "
            "dispatch alias name=\"%s\" export=\"%s\" "
            "address=0x%llx thunk=0x%llx\n",
            p.normalized_dll.c_str(), entry.name.c_str(),
            static_cast<unsigned long long>(
                p.image_base + stub_rva + 21),
            static_cast<unsigned long long>(
                entry.thunk));
    }
}

void write_wow64_service_stub(
    const SyntheticImageWriter& w,
    const SyntheticImageParams& p,
    const SyntheticExportLayout& layout,
    const SyntheticExport& entry,
    u32 stub_rva,
    u32 number
) {
    auto& image = w.image;
    // The WoW64 service stub, 16 bytes
    // (nt_debug_services_probe32.entry.expected, "entry stub"):
    //   mov eax, service_number
    //   mov edx, gate
    //   call edx
    //   ret n
    //   nop
    // The gate jumps through Wow64Transition to a far jump
    // into the 64-bit code segment; Vitreo dispatches the
    // service EAX names there (pe::WOW64_GATE_ADDRESS). A
    // guest may also make the call itself, with the number
    // and the gate it read from a stub.
    std::fill_n(image.begin() +
                    static_cast<std::ptrdiff_t>(stub_rva),
                layout.service_stride, Byte{0x90});
    image[stub_rva + 0] = 0xB8;
    w.put32(stub_rva + 1, number);
    image[stub_rva + 5] = 0xBA;
    w.put32(stub_rva + 6, static_cast<u32>(p.image_base + layout.gate_rva));
    image[stub_rva + 10] = 0xFF;
    image[stub_rva + 11] = 0xD2;
    if (entry.stdcall_bytes == 0) {
        image[stub_rva + 12] = 0xC3;
    } else {
        image[stub_rva + 12] = 0xC2;
        w.put16(stub_rva + 13, entry.stdcall_bytes);
    }
}

void write_x64_export_veneer(
    const SyntheticImageWriter& w,
    const SyntheticImageParams& p,
    const SyntheticExport& entry,
    u32 stub_rva,
    usize slot_rva
) {
    auto& image = w.image;
    // `jmp qword ptr [rip+rel32]` through the module's own pointer slot,
    // then int3 padding: the bytes of a Windows export that forwards to
    // another module (api_entry_bytes on Windows 11: kernel32!
    // GetSystemFirmwareTable is 48 FF 25 rel32 CC..., CreateFileA FF 25
    // rel32 CC...). A veneer that carried its target inline, `FF 25 00 00
    // 00 00; dq target`, is byte for byte an inline hook's far jump, and a
    // program that checks its system calls for hooks sees every export
    // hooked.
    //
    // The target is the export's guest implementation when it has one
    // (guest_accel.hpp), so the import links through ordinary guest code.
    // Every register reaches the export as its caller left it, as a jump to
    // the export's own code does on Windows: __chkstk takes its size in RAX
    // and changes no register at all (k32_ntdll_misc_forwarder_probe), which
    // a `mov rax, imm64; jmp rax` veneer could not keep.
    constexpr u32 kJumpBytes = 7;
    image[stub_rva + 0] = 0x48;
    image[stub_rva + 1] = 0xFF;
    image[stub_rva + 2] = 0x25;
    w.put32(stub_rva + 3, static_cast<u32>(slot_rva - (stub_rva + kJumpBytes)));
    for (u32 i = kJumpBytes; i < 16; ++i) image[stub_rva + i] = 0xCC;
    w.put64(slot_rva, p.registry.guest_entry(entry.thunk));
}

void write_x86_export_veneer(
    const SyntheticImageWriter& w,
    const SyntheticImageParams& p,
    const SyntheticExport& entry,
    u32 stub_rva
) {
    auto& image = w.image;
    // A 32-bit export starts as Windows' own do, with the
    // hot-patch prologue `mov edi, edi; push ebp; mov ebp,
    // esp` (export_prologue_probe: ntdll, kernel32 and user32
    // exports all begin 8B FF 55 8B EC). A program that
    // patches an export copies its first five bytes somewhere
    // else and jumps back to byte five, which only works for
    // position-independent instructions: a leading `jmp
    // rel32` sent the copy to an unrelated address. The frame
    // is undone again, so every register and the stack reach
    // the thunk as the caller left them (RtlUserThreadStart
    // takes its routine in EAX: suspended_child_context_probe
    // REDIRECT), and the jump is `jmp rel32`.
    image[stub_rva + 0] = 0x8B;   // mov edi, edi
    image[stub_rva + 1] = 0xFF;
    image[stub_rva + 2] = 0x55;   // push ebp
    image[stub_rva + 3] = 0x8B;   // mov ebp, esp
    image[stub_rva + 4] = 0xEC;
    image[stub_rva + 5] = 0x5D;   // pop ebp
    const u32 next = static_cast<u32>(p.image_base + stub_rva + 11);
    image[stub_rva + 6] = 0xE9;   // jmp thunk
    w.put32(stub_rva + 7, static_cast<u32>(entry.thunk) - next);
    image[stub_rva + 11] = 0xCC;
}

/// Writes every export's name, ordinal and function entry and its stub;
/// returns NtQueryInformationProcess's RVA (0 when absent) for the diagnostic.
[[nodiscard]] u32 write_synthetic_export_entries(
    const SyntheticImageWriter& w,
    const SyntheticImageParams& p,
    const std::vector<SyntheticExport>& exports,
    const SyntheticServiceLayout& services,
    const SyntheticExportLayout& layout,
    std::vector<GuestAddr>& service_thunks,
    ParsedExports& published_exports
) {
    auto& image = w.image;
    const bool ntdll_image = layout.ntdll_image;
    u32 query_process_rva = 0;
    for (usize i = 0; i < exports.size(); ++i) {
        const auto& entry = exports[i];
        const u32 ordinal_index =
            static_cast<u32>(entry.ordinal) - layout.ordinal_base;
        const u32 stub_rva = static_cast<u32>(layout.stub_rvas[i]);
        const GuestAddr export_address = p.image_base + stub_rva;
        w.put32(layout.names_rva + i * sizeof(u32), layout.name_rvas[i]);
        w.put16(layout.ordinals_rva + i * sizeof(u16),
                static_cast<u16>(ordinal_index));
        w.put_string(layout.name_rvas[i], entry.name);
        if (const u32 forwarder_rva = layout.forwarder_rvas[i]) {
            w.put32(layout.functions_rva + ordinal_index * sizeof(u32), forwarder_rva);
            w.put_string(forwarder_rva, entry.forwarder);
            published_exports.forwarders_by_name.emplace(entry.name, entry.forwarder);
            published_exports.forwarders_by_ordinal.emplace(entry.ordinal, entry.forwarder);
            continue;
        }
        w.put32(layout.functions_rva + ordinal_index * sizeof(u32), stub_rva);
        published_exports.by_name.emplace(entry.name, export_address);
        published_exports.by_ordinal.emplace(entry.ordinal,
                                              export_address);
        if (module_diag_enabled() && ntdll_image) {
            std::fprintf(stderr,
                         "[module-diag] ntdll export=%s rva=0x%x ordinal=%u\n",
                         entry.name.c_str(), stub_rva, entry.ordinal);
        }
        if (services.native_alias_target[i].has_value()) continue;
        if (is_transition_variable(entry)) continue;
        if (entry.name == "NtQueryInformationProcess") {
            query_process_rva = stub_rva;
        }

        const bool native_service = services.service_number[i].has_value();
        if (native_service) {
            service_thunks[*services.service_number[i]] = entry.thunk;
        }
        const bool debug_breakpoint =
            ntdll_image &&
            (entry.name == "DbgBreakPoint" ||
             entry.name == "DbgUserBreakPoint");
        const auto code = ntdll_export_code(ntdll_image, entry.name, p.is_64bit);
        if (!code.empty()) {
            std::copy(code.begin(), code.end(), image.begin() + stub_rva);
        } else if (debug_breakpoint) {
            // These ntdll routines are executable breakpoint entry
            // points, not host-dispatch veneers. A direct call must
            // execute INT3 and, if exception handling continues,
            // return to its caller.
            image[stub_rva + 0] = 0xCC;
            image[stub_rva + 1] = 0xC3;
        } else if (native_service && p.is_64bit) {
            write_x64_service_stub(
                w, p, entry, stub_rva,
                services.service_base + *services.service_number[i]);
        } else if (native_service) {
            write_wow64_service_stub(
                w, p, layout, entry, stub_rva,
                services.service_base + *services.service_number[i]);
        } else if (p.is_64bit) {
            write_x64_export_veneer(w, p, entry, stub_rva, layout.veneer_slot_rvas[i]);
        } else {
            write_x86_export_veneer(w, p, entry, stub_rva);
        }
    }
    return query_process_rva;
}

void write_wow64_service_gate(
    const SyntheticImageWriter& w,
    const SyntheticImageParams& p,
    const SyntheticExportLayout& layout
) {
    auto& image = w.image;
    const usize gate_rva = layout.gate_rva;
    const usize transition_rva = layout.transition_rva;
    if (gate_rva != 0) {
        image[gate_rva + 0] = 0xFF;
        image[gate_rva + 1] = 0x25;
        w.put32(gate_rva + 2, static_cast<u32>(p.image_base + transition_rva));
        w.put32(transition_rva, static_cast<u32>(pe::WOW64_GATE_ADDRESS));
        if (layout.ntdll_image && p.register_aliases) {
            p.registry.register_data_export(
                "ntdll.dll", kWow64Transition, p.image_base + transition_rva);
        }
    }
}

void write_service_unwind_entry(
    const SyntheticImageWriter& w,
    const SyntheticImageParams& p,
    const SyntheticExportLayout& layout,
    bool win32u_image,
    usize data_directory,
    usize code_rva,
    u32& ntdll_exception_rva,
    u32& ntdll_exception_size
) {
    auto& image = w.image;
    const usize stubs_end = layout.stubs_end;
    // Windows ntdll publishes a RUNTIME_FUNCTION for every service
    // veneer. Without one, an exception whose PC is inside a stub is
    // not a leaf the unwinder can step out of, and the process
    // terminates. One leaf entry covers the whole veneer range: none
    // of these stubs allocate a frame, so the return address is [RSP].
    if ((layout.ntdll_image || win32u_image) && p.is_64bit &&
        stubs_end + 16 <= p.resource_rva) {
        const u32 unwind_rva = static_cast<u32>(stubs_end);
        image[unwind_rva + 0] = 0x01;
        image[unwind_rva + 1] = 0;
        image[unwind_rva + 2] = 0;
        image[unwind_rva + 3] = 0;
        const u32 rf_rva = unwind_rva + 4;
        w.put32(rf_rva + 0, static_cast<u32>(code_rva));
        w.put32(rf_rva + 4, static_cast<u32>(stubs_end));
        w.put32(rf_rva + 8, unwind_rva);
        w.put32(data_directory + 24, rf_rva);
        w.put32(data_directory + 28, 12);
        ntdll_exception_rva = rf_rva;
        ntdll_exception_size = 12;
    }
}

void write_wow64_api_return_table(
    const SyntheticImageWriter& w,
    const SyntheticImageParams& p,
    const SyntheticExportLayout& layout
) {
    auto& image = w.image;
    const usize stubs_end = layout.stubs_end;
    // WoW64: `ret N` for every stdcall byte count, where a thread
    // blocked in an API is reported (NTDLL_WOW64_API_RETURN_RVA).
    if (layout.ntdll_image && !p.is_64bit) {
        constexpr usize table = NTDLL_WOW64_API_RETURN_RVA;
        if (stubs_end <= table &&
            table + NTDLL_WOW64_API_RETURN_BYTES <= p.resource_rva) {
            for (u32 n = 0; n < NTDLL_WOW64_API_RETURN_BYTES; n += 4) {
                if (n == 0) {
                    image[table] = 0xC3;
                    image[table + 1] = 0xCC;
                    image[table + 2] = 0xCC;
                    image[table + 3] = 0xCC;
                } else {
                    image[table + n] = 0xC2;
                    w.put16(table + n + 1, static_cast<u16>(n));
                    image[table + n + 3] = 0xCC;
                }
            }
        } else {
            std::fprintf(stderr,
                         "[module] ntdll API-return table does not fit "
                         "(stubs end at 0x%zx)\n", stubs_end);
        }
    }
}

/// Materializes the laid-out export directory and stubs, or reports an
/// overflow when they do not fit below the .rsrc page.
void write_synthetic_export_image(
    const SyntheticImageWriter& w,
    const SyntheticImageParams& p,
    const std::vector<SyntheticExport>& exports,
    const SyntheticServiceLayout& services,
    const SyntheticExportLayout& layout,
    usize code_rva,
    ParsedExports& published_exports,
    u32& ntdll_exception_rva,
    u32& ntdll_exception_size
) {
    const usize stubs_end = layout.stubs_end;
    std::vector<GuestAddr> service_thunks(services.service_count, 0);
    if (stubs_end <= p.resource_rva) {
        const usize data_directory =
            p.optional_offset + (p.is_64bit ? 0x70u : 0x60u);
        write_synthetic_export_directory(
            w, layout, data_directory, exports.size(), p.normalized_dll);
        const u32 query_process_rva = write_synthetic_export_entries(
            w, p, exports, services, layout, service_thunks, published_exports);
        write_wow64_service_gate(w, p, layout);
        // The stubs' SYSCALL / SYSENTER / INT 2Eh enter the service EAX
        // names; publish the table that number indexes.
        if (layout.ntdll_image && p.register_aliases) {
            p.registry.publish_native_services(std::move(service_thunks));
        } else if (services.win32u_image && p.register_aliases) {
            p.registry.publish_native_services(std::move(service_thunks),
                                               kWin32kServiceTable);
        }
        write_service_unwind_entry(
            w, p, layout, services.win32u_image, data_directory, code_rva,
            ntdll_exception_rva, ntdll_exception_size);
        write_wow64_api_return_table(w, p, layout);
        if (module_diag_enabled()) {
            std::fprintf(
                stderr,
                "[module-diag] synthetic name=\"%s\" base=0x%llx "
                "exports=%zu ordinal_base=%u functions=%u "
                "directory=0x%x+0x%zx NtQueryInformationProcess=0x%x\n",
                p.normalized_dll.c_str(),
                static_cast<unsigned long long>(p.image_base),
                exports.size(), layout.ordinal_base, layout.function_count,
                layout.export_rva,
                layout.export_data_end - layout.export_rva, query_process_rva);
        }
    } else {
        std::fprintf(
            stderr,
            "[module] synthetic export image overflow name=\"%s\" "
            "exports=%zu required=0x%zx slot=0x%zx\n",
            p.normalized_dll.c_str(), exports.size(), stubs_end,
            w.image.size());
    }
}

void write_export_section_header(
    const SyntheticImageWriter& w,
    usize section_offset,
    usize code_rva
) {
    static constexpr char export_section_name[] = ".edata";
    std::copy(std::begin(export_section_name),
              std::end(export_section_name) - 1,
              w.image.begin() + static_cast<std::ptrdiff_t>(section_offset));
    w.put32(section_offset + 0x08,
            static_cast<u32>(code_rva - 0x1000)); // VirtualSize
    w.put32(section_offset + 0x0C, 0x1000);     // VirtualAddress
    w.put32(section_offset + 0x10,
            static_cast<u32>(code_rva - 0x1000)); // SizeOfRawData
    w.put32(section_offset + 0x14, 0x1000);       // PointerToRawData
    w.put32(section_offset + 0x24, 0x40000040); // initialized data | read
}

void write_code_section_header(
    const SyntheticImageWriter& w,
    usize code_section_offset,
    usize code_rva,
    usize code_end
) {
    w.put32(code_section_offset + 0x08,
            static_cast<u32>(code_end - code_rva)); // VirtualSize
    w.put32(code_section_offset + 0x0C,
            static_cast<u32>(code_rva)); // VirtualAddress
    w.put32(code_section_offset + 0x10,
            static_cast<u32>(code_end - code_rva)); // SizeOfRawData
    w.put32(code_section_offset + 0x14,
            static_cast<u32>(code_rva)); // PointerToRawData
    w.put32(code_section_offset + 0x24, 0x60000020); // code | execute | read
}

/// One resource directory: a 16-byte header and its single 8-byte entry.
void write_resource_directory(
    const SyntheticImageWriter& w,
    usize resource_rva,
    usize at,
    u32 id,
    u32 target
) {
    w.put16(resource_rva + at + 14, 1);   // NumberOfIdEntries
    w.put32(resource_rva + at + 16, id);  // entry: Id
    w.put32(resource_rva + at + 20, target);
}

/// Writes the .rsrc page and its section header; returns the section's
/// initialized size, or 0 when the version resource was not written.
[[nodiscard]] usize write_synthetic_version_resource(
    const SyntheticImageWriter& w,
    const SyntheticImageParams& p,
    usize nt_offset,
    usize code_section_offset
) {
    const usize resource_rva = p.resource_rva;
    const usize image_size = p.image_size;
    usize resource_initialized = 0;
    const std::vector<u8> version =
        make_synthetic_system_version_resource(p.normalized_dll);
    // Each directory is a 16-byte header and one 8-byte entry.
    constexpr usize kRoot = 0x00, kNameDir = 0x18, kLangDir = 0x30;
    constexpr usize kDataEntry = 0x48, kData = 0x58;
    if (!version.empty() && kData + version.size() <= 0x1000) {
        constexpr u32 kSubdirectory = 0x80000000u;
        write_resource_directory(w, resource_rva, kRoot, 16, kSubdirectory | kNameDir);   // RT_VERSION
        write_resource_directory(w, resource_rva, kNameDir, 1, kSubdirectory | kLangDir); // VS_VERSION_INFO
        write_resource_directory(w, resource_rva, kLangDir, 0x0409, kDataEntry);          // leaf
        w.put32(resource_rva + kDataEntry,
                static_cast<u32>(resource_rva + kData));    // OffsetToData (RVA)
        w.put32(resource_rva + kDataEntry + 4,
                static_cast<u32>(version.size()));          // Size
        std::copy(version.begin(), version.end(),
                  w.image.begin() +
                      static_cast<std::ptrdiff_t>(resource_rva + kData));
        const usize resource_size = kData + version.size();
        const usize data_directory =
            p.optional_offset + (p.is_64bit ? 0x70u : 0x60u);
        w.put32(data_directory + 16, static_cast<u32>(resource_rva));
        w.put32(data_directory + 20, static_cast<u32>(resource_size));

        static constexpr char resource_section_name[] = ".rsrc";
        const usize resource_section_offset = code_section_offset + 40;
        std::copy(std::begin(resource_section_name),
                  std::end(resource_section_name) - 1,
                  w.image.begin() + static_cast<std::ptrdiff_t>(
                                        resource_section_offset));
        w.put32(resource_section_offset + 0x08,
                static_cast<u32>(resource_size));           // VirtualSize
        w.put32(resource_section_offset + 0x0C,
                static_cast<u32>(resource_rva));            // VirtualAddress
        w.put32(resource_section_offset + 0x10,
                static_cast<u32>(image_size - resource_rva)); // SizeOfRawData
        w.put32(resource_section_offset + 0x14,
                static_cast<u32>(resource_rva));            // PointerToRawData
        w.put32(resource_section_offset + 0x24,
                0x40000040); // initialized data | read
        w.put16(nt_offset + 6, 3);
        resource_initialized = image_size - resource_rva;
    }
    return resource_initialized;
}

[[nodiscard]] bool is_kernelbase_name(std::string_view dll_name) {
    std::string n(dll_name);
    std::transform(n.begin(), n.end(), n.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return n == "kernelbase.dll" || n == "kernelbase";
}

/// kernelbase's `fothk` section: the x64 host-code block (thunk slab, CRT
/// accelerators, CFG stubs) at the end of the image. Real kernelbase has an
/// executable section of that name for its forwarder thunks. The file
/// carries the slab's unpatched bytes; the other two parts are written at
/// run time and are zero in the file.
void write_host_code_section_header(
    const SyntheticImageWriter& w,
    usize nt_offset,
    usize section_table,
    usize rva,
    usize size
) {
    u16 count = 0;
    std::memcpy(&count, w.image.data() + nt_offset + 6, sizeof count);
    const usize header = section_table + usize{40} * count;
    static constexpr char name[] = "fothk";
    std::copy(std::begin(name), std::end(name) - 1,
              w.image.begin() + static_cast<std::ptrdiff_t>(header));
    w.put32(header + 0x08, static_cast<u32>(size));  // VirtualSize
    w.put32(header + 0x0C, static_cast<u32>(rva));   // VirtualAddress
    w.put32(header + 0x10, static_cast<u32>(size));  // SizeOfRawData
    w.put32(header + 0x14, static_cast<u32>(rva));   // PointerToRawData
    w.put32(header + 0x24, 0x60000020);              // code | execute | read
    w.put16(nt_offset + 6, static_cast<u16>(count + 1));
    fill_thunk_slab_pattern(std::span<Byte>(
        w.image.data() + rva, static_cast<usize>(kX64AccelOffset)));
}

void write_synthetic_checksum(const SyntheticImageWriter& w, usize optional_offset) {
    auto& image = w.image;
    // IMAGE_OPTIONAL_HEADER.CheckSum is the folded sum of every 16-bit word
    // in the file (with this field treated as zero), plus the file length.
    // CheckSumMappedFile exposes it and system-image integrity consumers may
    // verify it directly from the bytes returned by NtReadFile.
    const usize checksum_offset = optional_offset + 0x40;
    u64 checksum = 0;
    for (usize offset = 0; offset < image.size(); offset += 2) {
        u16 word = 0;
        if (offset != checksum_offset && offset != checksum_offset + 2) {
            word = image[offset];
            if (offset + 1 < image.size()) {
                word |= static_cast<u16>(image[offset + 1]) << 8;
            }
        }
        checksum += word;
        checksum = (checksum & 0xFFFFu) + (checksum >> 16);
    }
    checksum = (checksum & 0xFFFFu) + (checksum >> 16);
    checksum += image.size();
    w.put32(checksum_offset, static_cast<u32>(checksum));
}

} // namespace

[[nodiscard]] GuestAddr synthetic_image_size(
    const ThunkRegistry& registry,
    std::string_view dll_name,
    bool is_64bit,
    GuestAddr image_base
) {
    const GuestAddr floor = synthetic_module_image_size(dll_name);
    std::string normalized_dll(dll_name);
    std::transform(
        normalized_dll.begin(), normalized_dll.end(), normalized_dll.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (normalized_dll.find('.') == std::string::npos) normalized_dll += ".dll";
    if (normalized_dll == "ntdll.dll") return floor;
    // x64 kernelbase ends where the thunk slab begins (host_code_layout.hpp),
    // so its size is fixed rather than rounded from its exports.
    if (is_64bit && normalized_dll == "kernelbase.dll" && image_base != 0 &&
        registry.thunk_base() != 0 &&
        image_base + kX64KernelbaseImageSize == registry.thunk_base()) {
        return kX64KernelbaseImageSize;
    }
    std::vector<SyntheticExport> exports =
        collect_synthetic_exports(registry, normalized_dll, is_64bit);
    if (exports.empty()) return floor;
    const SyntheticServiceLayout services =
        assign_synthetic_service_numbers(exports, normalized_dll, is_64bit);
    assign_synthetic_ordinals(exports);
    usize code_rva = 0x2000;
    const SyntheticExportLayout layout = lay_out_synthetic_exports(
        exports, services, normalized_dll, is_64bit, code_rva);
    // The .rsrc page follows the stubs.
    const usize required = layout.stubs_end + 0x1000;
    const usize slots = (required + SYNTHETIC_MODULE_SLOT_SIZE - 1) /
                        SYNTHETIC_MODULE_SLOT_SIZE;
    return std::max<GuestAddr>(floor, slots * SYNTHETIC_MODULE_SLOT_SIZE);
}

[[nodiscard]] GuestAddr synthetic_file_size(
    const ThunkRegistry& registry,
    std::string_view dll_name,
    bool is_64bit,
    GuestAddr image_base
) {
    const GuestAddr size =
        synthetic_image_size(registry, dll_name, is_64bit, image_base);
    const bool claims_host_code =
        is_64bit && registry.thunk_base() != 0 && image_base != 0 &&
        image_base + size == registry.thunk_base() &&
        is_kernelbase_name(dll_name);
    return size + (claims_host_code ? kX64HostCodeSpan : 0);
}

[[nodiscard]] SyntheticPeImage build_synthetic_pe_image(
    GuestAddr image_base,
    bool is_64bit,
    std::string_view dll_name,
    ThunkRegistry& registry,
    bool register_aliases
) {
    const usize image_size =
        synthetic_image_size(registry, dll_name, is_64bit, image_base);
    // kernelbase placed directly below the thunk slab claims Vitreo's x64
    // host-code block as its `fothk` section (host_code_layout.hpp). Anywhere
    // else (unit tests, a file built for an unloaded module) it is a plain
    // image.
    const bool claims_host_code =
        is_64bit && registry.thunk_base() != 0 &&
        image_base + image_size == registry.thunk_base() &&
        is_kernelbase_name(dll_name);
    const usize extension = claims_host_code ? kX64HostCodeSpan : 0;
    // The last page is the .rsrc section: one RT_VERSION resource, the
    // VS_VERSIONINFO GetFileVersionInfo reports for this module. The image is
    // also the file served at the module's path, so a process that parses
    // that file sees the version the API returns.
    const usize resource_rva = image_size - 0x1000;
    constexpr usize nt_offset = 0x80;
    constexpr usize optional_offset = nt_offset + 4 + 20;
    const usize optional_size = is_64bit ? 0xF0 : 0xE0;
    const usize section_offset = optional_offset + optional_size;

    std::vector<Byte> image(image_size + extension, 0);
    u32 ntdll_exception_rva = 0;
    u32 ntdll_exception_size = 0;
    ParsedExports published_exports;
    usize code_rva = 0x2000;
    const SyntheticImageWriter w{image};

    write_synthetic_pe_headers(
        w, image_base, is_64bit, image_size + extension, nt_offset,
        optional_offset, optional_size);

    // Materialize a real IMAGE_EXPORT_DIRECTORY. Some Windows components do
    // not call GetProcAddress; they parse the module's PE export table
    // directly. Each EAT
    // entry therefore points at a tiny in-image jump veneer which transfers
    // control to the corresponding Vitreo thunk.
    std::string normalized_dll(dll_name);
    std::transform(
        normalized_dll.begin(), normalized_dll.end(), normalized_dll.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const SyntheticImageParams params{
        image_base, is_64bit, image_size, resource_rva, optional_offset,
        normalized_dll, registry, register_aliases};

    std::vector<SyntheticExport> exports =
        collect_synthetic_exports(registry, normalized_dll, is_64bit);
    const SyntheticServiceLayout services =
        assign_synthetic_service_numbers(exports, normalized_dll, is_64bit);
    assign_synthetic_ordinals(exports);

    if (!exports.empty()) {
        const SyntheticExportLayout layout = lay_out_synthetic_exports(
            exports, services, normalized_dll, is_64bit, code_rva);
        write_synthetic_export_image(
            w, params, exports, services, layout, code_rva, published_exports,
            ntdll_exception_rva, ntdll_exception_size);
    }

    write_export_section_header(w, section_offset, code_rva);

    static constexpr char code_section_name[] = ".text";
    const usize code_section_offset = section_offset + 40;
    std::copy(std::begin(code_section_name), std::end(code_section_name) - 1,
              image.begin() +
                  static_cast<std::ptrdiff_t>(code_section_offset));
    // .text ends where .rsrc begins; an export image too large to leave that
    // page (none is: ucrtbase, the largest, ends near 0xB100) keeps the old
    // two-section layout with .text to the end of the slot.
    const bool with_resource = code_rva <= resource_rva;
    const usize code_end = with_resource ? resource_rva : image_size;
    write_code_section_header(w, code_section_offset, code_rva, code_end);

    // PE format, "The .rsrc Section": a three-level directory tree (type,
    // name, language) whose offsets are relative to the section start, ending
    // in an IMAGE_RESOURCE_DATA_ENTRY whose OffsetToData is an RVA.
    // RT_VERSION (16), VS_VERSION_INFO (1), language 0x0409 -- the language
    // of the block's own Translation entry.
    usize resource_initialized = 0;
    if (with_resource) {
        resource_initialized = write_synthetic_version_resource(
            w, params, nt_offset, code_section_offset);
    }
    // The optional-header aggregates describe the section table, not merely
    // loader allocation. Keep them coherent with the file-backed sections so
    // a guest parsing the on-disk PE observes a valid image.
    if (extension != 0) {
        write_host_code_section_header(w, nt_offset, section_offset,
                                       image_size, extension);
    }
    w.put32(optional_offset + 0x04,
            static_cast<u32>(code_end - code_rva + extension)); // SizeOfCode
    w.put32(optional_offset + 0x08,
            static_cast<u32>(code_rva - 0x1000 +
                             resource_initialized)); // SizeOfInitializedData
    w.put32(optional_offset + 0x14, static_cast<u32>(code_rva)); // BaseOfCode

    write_synthetic_checksum(w, optional_offset);
    SyntheticPeImage result{
        std::move(image), image_size, image_size + extension,
        std::move(published_exports), code_rva,
        code_end - code_rva, ntdll_exception_rva, ntdll_exception_size};
    return result;
}

[[nodiscard]] GuestAddr well_known_synthetic_base(
    std::string_view dll_base,
    bool is_64bit,
    GuestAddr x64_synthetic_arena
) {
    if (dll_base == "kernel32") {
        return is_64bit ? x64_synthetic_arena : KERNEL32_BASE;
    }
    if (dll_base == "ntdll") {
        return is_64bit ? x64_synthetic_arena + 0x10000 : NTDLL_BASE;
    }
    if (dll_base == "user32") {
        return is_64bit ? x64_synthetic_arena + (USER32_BASE - SYNTHETIC_MODULE_BASE_X86) : USER32_BASE;
    }
    return 0;
}

[[nodiscard]] Result<std::vector<u8>, capsule::VfsError> module_read_all_bytes(
    capsule::Vfs& vfs,
    std::string_view win_path
) {
    auto h = vfs.open(win_path,
                      capsule::AccessMode::Read,
                      capsule::ShareMode::Read,
                      capsule::CreationDisposition::OpenExisting);
    if (h.is_err()) {
        return Result<std::vector<u8>, capsule::VfsError>::err(h.error());
    }

    std::vector<u8> data;
    // Best-effort reserve (avoids dependence on size being stable at stat-time).
    if (auto st = vfs.stat(win_path); st.is_ok()) {
        data.reserve(static_cast<usize>(st.value().size));
    }

    std::array<u8, 64 * 1024> buf{};
    for (;;) {
        auto chunk = vfs.read(h.value(), std::span<u8>(buf.data(), buf.size()));
        if (chunk.is_err()) {
            (void)vfs.close(h.value());
            return Result<std::vector<u8>, capsule::VfsError>::err(chunk.error());
        }
        if (chunk.value() == 0) {
            break;
        }
        data.insert(data.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(chunk.value()));
    }

    (void)vfs.close(h.value());
    return Result<std::vector<u8>, capsule::VfsError>::ok(std::move(data));
}

[[nodiscard]] ParsedExports parse_exports_from_file(
    std::span<const u8> pe_data,
    const pe::ParsedPe& pe,
    GuestAddr image_base
) {
    ParsedExports out{};
    if (!pe.has_exports()) {
        return out;
    }

    const u32 exp_rva = pe.data_directories[pe::DIR_EXPORT].VirtualAddress;
    auto exp_off_res = pe.rva_to_file_offset(exp_rva);
    if (exp_off_res.is_err()) {
        return out;
    }
    const u32 exp_off = exp_off_res.value();
    if (exp_off + sizeof(pe::ExportDirectory) > pe_data.size()) {
        return out;
    }

    pe::ExportDirectory dir{};
    std::memcpy(&dir, pe_data.data() + exp_off, sizeof(dir));
    if (dir.NumberOfFunctions == 0 || dir.AddressOfFunctions == 0) {
        return out;
    }

    // Ordinal table: fill all function RVAs
    auto eat_off_res = pe.rva_to_file_offset(dir.AddressOfFunctions);
    if (eat_off_res.is_err()) {
        return out;
    }
    const u32 eat_off = eat_off_res.value();
    const usize eat_bytes = static_cast<usize>(dir.NumberOfFunctions) * sizeof(u32);
    if (static_cast<usize>(eat_off) + eat_bytes > pe_data.size()) {
        return out;
    }
    // An EAT entry whose RVA lands inside the export directory itself is a
    // forwarder: the "address" is really an ASCII "TargetDll.ExportName"
    // string (Microsoft Learn, PE Format / Export Address Table). Handing the
    // guest image_base + that RVA hands it the string, and calling it faults
    // with STATUS_ILLEGAL_INSTRUCTION somewhere in .rdata.
    const u32 exp_size = pe.data_directories[pe::DIR_EXPORT].Size;
    const auto read_forwarder = [&](u32 rva) -> std::string {
        auto off_res = pe.rva_to_file_offset(rva);
        if (off_res.is_err()) {
            return {};
        }
        std::string text;
        for (usize p = off_res.value(); p < pe_data.size(); ++p) {
            const char c = static_cast<char>(pe_data[p]);
            if (c == '\0') {
                break;
            }
            text.push_back(c);
        }
        return text;
    };

    for (u32 i = 0; i < dir.NumberOfFunctions; ++i) {
        u32 func_rva = 0;
        std::memcpy(&func_rva, pe_data.data() + eat_off + i * sizeof(u32), sizeof(u32));
        if (func_rva == 0) {
            // A hole in the ordinal space: no export with this ordinal.
            continue;
        }
        const u16 ordinal = static_cast<u16>(dir.Base + i);
        if (func_rva >= exp_rva && func_rva < exp_rva + exp_size) {
            std::string target = read_forwarder(func_rva);
            if (!target.empty()) {
                out.forwarders_by_ordinal[ordinal] = std::move(target);
                continue;
            }
        }
        out.by_ordinal[ordinal] = static_cast<GuestAddr>(image_base + func_rva);
    }

    // Name table: map names to ordinals and RVAs
    if (dir.NumberOfNames == 0 || dir.AddressOfNames == 0 || dir.AddressOfNameOrdinals == 0) {
        return out;
    }

    auto names_off_res = pe.rva_to_file_offset(dir.AddressOfNames);
    auto ords_off_res  = pe.rva_to_file_offset(dir.AddressOfNameOrdinals);
    if (names_off_res.is_err() || ords_off_res.is_err()) {
        return out;
    }
    const u32 names_off = names_off_res.value();
    const u32 ords_off  = ords_off_res.value();
    const usize names_bytes = static_cast<usize>(dir.NumberOfNames) * sizeof(u32);
    const usize ords_bytes  = static_cast<usize>(dir.NumberOfNames) * sizeof(u16);
    if (static_cast<usize>(names_off) + names_bytes > pe_data.size() ||
        static_cast<usize>(ords_off) + ords_bytes > pe_data.size()) {
        return out;
    }

    for (u32 i = 0; i < dir.NumberOfNames; ++i) {
        u32 name_rva = 0;
        u16 ord_index = 0;
        std::memcpy(&name_rva, pe_data.data() + names_off + i * sizeof(u32), sizeof(u32));
        std::memcpy(&ord_index, pe_data.data() + ords_off + i * sizeof(u16), sizeof(u16));

        auto name_off_res = pe.rva_to_file_offset(name_rva);
        if (name_off_res.is_err()) {
            continue;
        }
        const u32 name_off = name_off_res.value();
        if (name_off >= pe_data.size()) {
            continue;
        }
        std::string func_name;
        for (usize p = name_off; p < pe_data.size(); ++p) {
            char c = static_cast<char>(pe_data[p]);
            if (c == '\0') {
                break;
            }
            func_name.push_back(c);
        }
        if (func_name.empty()) {
            continue;
        }

        const u16 ordinal = static_cast<u16>(dir.Base + ord_index);
        auto it = out.by_ordinal.find(ordinal);
        if (it != out.by_ordinal.end()) {
            out.by_name.emplace(std::move(func_name), it->second);
            continue;
        }
        auto fwd = out.forwarders_by_ordinal.find(ordinal);
        if (fwd != out.forwarders_by_ordinal.end()) {
            out.forwarders_by_name.emplace(std::move(func_name), fwd->second);
        }
    }

    return out;
}

void patch_guard_cf_load_config(GuestMemory& memory,
                                ThunkRegistry& registry,
                                const pe::ParsedPe& pe,
                                GuestAddr image_base,
                                const char* dbg_path) {
    if (pe.num_data_directories <= pe::DIR_LOAD_CONFIG) {
        return;
    }

    const auto& dir = pe.data_directories[pe::DIR_LOAD_CONFIG];
    if (dir.VirtualAddress == 0 || dir.Size < sizeof(u32)) {
        return;
    }

    auto check_thunk = registry.get_thunk_address(
        "vitreo-cfg.dll", "__guard_check_icall");
    auto dispatch_thunk = registry.get_thunk_address(
        "vitreo-cfg.dll", "__guard_dispatch_icall");
    if (check_thunk.is_err() || dispatch_thunk.is_err()) {
        return;
    }
    // Guest-code stubs first; see the identical choice in run.cpp. Every
    // guarded indirect call in a CFG image reaches this pointer, so it must
    // not be a host thunk when it can be a guest `ret`.
    const auto stubs = vitreo::pe::install_guard_cf_stubs(
        memory, pe.is_64bit ? registry.thunk_base() + kX64GuardCfStubOffset
                            : vitreo::pe::kGuardCfStubDefaultBase);
    const GuestAddr check_target =
        stubs.check != 0 ? stubs.check : check_thunk.value();
    const GuestAddr dispatch_target =
        stubs.dispatch != 0 ? stubs.dispatch : dispatch_thunk.value();
    const bool patched = vitreo::pe::initialize_load_config_guard_cf(
        memory, pe, image_base, check_target, dispatch_target);
    VITREO_TRACE("[module] GuardCF %s for \"%s\": check=0x%llx dispatch=0x%llx\n",
        patched ? "initialized" : "initialization failed",
        dbg_path ? dbg_path : "<unknown>",
        static_cast<unsigned long long>(check_target),
        static_cast<unsigned long long>(dispatch_target));
}

[[nodiscard]] GuestAddr lookup_runtime_function_in_table(GuestMemory& memory,
                                                         GuestAddr base,
                                                         u32 exception_rva,
                                                         u32 exception_size,
                                                         GuestAddr control_pc) {
    if (exception_rva == 0 || exception_size < 12 || control_pc < base) {
        return 0;
    }

    const u32 control_rva = static_cast<u32>(control_pc - base);
    const GuestAddr table_addr = base + exception_rva;
    const u32 entry_count = exception_size / 12;

    // Microsoft PE/COFF, "The .pdata Section": the RUNTIME_FUNCTION records of
    // an x64 image are sorted in ascending BeginAddress order precisely so the
    // OS can binary-search them, and Windows resolves a ControlPc that no entry
    // covers (a leaf function) as "no entry" rather than by rescanning. Match
    // that: binary search, and report a miss as a miss.
    //
    // The table is a contiguous run of 12-byte records inside the image, so
    // resolve it to a host pointer once instead of paying two guest reads per
    // probe. If it does not resolve as one readable span (an image mapped
    // across region boundaries, a partially committed view), fall back to the
    // per-probe guest reads, which are correct either way.
    const u64 table_bytes = static_cast<u64>(entry_count) * 12;
    const u8* host_table = nullptr;
    if (table_bytes <= std::numeric_limits<usize>::max()) {
        const auto access =
            memory.probe_access(table_addr, static_cast<usize>(table_bytes));
        if (access.host_ptr != nullptr && access.readable) {
            host_table = access.host_ptr;
        }
    }

    auto entry_begin_end = [&](u32 index, u32& begin, u32& end) -> bool {
        if (host_table != nullptr) {
            std::memcpy(&begin, host_table + static_cast<usize>(index) * 12, 4);
            std::memcpy(&end, host_table + static_cast<usize>(index) * 12 + 4, 4);
            return true;
        }
        const GuestAddr entry_addr =
            table_addr + static_cast<GuestAddr>(index) * 12;
        auto b = memory.read_u32(entry_addr + 0);
        auto e = memory.read_u32(entry_addr + 4);
        if (b.is_err() || e.is_err()) return false;
        begin = b.value();
        end = e.value();
        return true;
    };

    u32 lo = 0;
    u32 hi = entry_count;
    while (lo < hi) {
        const u32 mid = lo + (hi - lo) / 2;
        u32 begin = 0;
        u32 end = 0;
        if (!entry_begin_end(mid, begin, end)) {
            return 0;
        }
        if (control_rva < begin) {
            hi = mid;
        } else if (control_rva >= end) {
            lo = mid + 1;
        } else {
            const GuestAddr entry = table_addr + static_cast<GuestAddr>(mid) * 12;
            // UnwindData with bit 0 set (RUNTIME_FUNCTION_INDIRECT, emitted
            // for function fragments) is the RVA + 1 of the entry that
            // describes the code; RtlLookupFunctionEntry returns that one
            // (measured: tools/oracle_probe/runtime_function_indirect, the
            // .NET 4.8 clr.dll has 10,029 such entries).
            const auto unwind = memory.read_u32(entry + 8);
            if (unwind.is_ok() && (unwind.value() & 1u) != 0) {
                return base + static_cast<GuestAddr>(unwind.value() - 1u);
            }
            return entry;
        }
    }

    return 0;
}

} // namespace vitreo::winapi::ntdll
