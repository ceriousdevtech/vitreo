// SPDX-License-Identifier: LGPL-2.1-only

/// @file ldr_modules.cpp
/// @brief ntdll loader module natives over ModuleManager and the PEB loader
///        lists (see ldr_modules.hpp).
///
/// Every rule below is a measurement from tests/oracle_data/ldr_modules_probe
/// (Windows 11 build 26200, x64 and x86 identical except where noted). The
/// natives never touch the thread's last error: ModuleManager reports through
/// it, so each entry point restores the caller's value.

#include "winapi/system/ntdll/ldr_modules.hpp"

#include "capsule/vfs/vfs.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/pe/imports/api_set_resolver.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/loader/module_internal.hpp"
#include "winapi/system/ntdll/ntdll.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "vitreo/case_fold.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline ntdll {

namespace {

// ntstatus.h values the shared table does not carry.
constexpr u32 kStatusSuccess = 0;
constexpr u32 kStatusAccessViolation = 0xC0000005u;
constexpr u32 kStatusInvalidParameter = 0xC000000Du;
constexpr u32 kStatusInvalidImageFormat = 0xC000007Bu;
constexpr u32 kStatusInvalidImageNotMz = 0xC000012Fu;
constexpr u32 kStatusInvalidImageProtect = 0xC0000130u;
constexpr u32 kStatusOrdinalNotFound = 0xC0000138u;
constexpr u32 kStatusEntrypointNotFound = 0xC0000139u;
constexpr u32 kStatusDllInitFailed = 0xC0000142u;
constexpr u32 kStatusSxsCantGenActCtx = 0xC0150002u;
constexpr u32 kStatusDllNotFound = nt_status::STATUS_DLL_NOT_FOUND;
constexpr u32 kStatusBufferTooSmall = nt_status::STATUS_BUFFER_TOO_SMALL;
constexpr u32 kStatusInfoLengthMismatch = nt_status::STATUS_INFO_LENGTH_MISMATCH;
constexpr u32 kStatusObjectNameNotFound = nt_status::STATUS_OBJECT_NAME_NOT_FOUND;
constexpr u32 kStatusNoMemory = nt_status::STATUS_NO_MEMORY;
constexpr u32 kStatusNotImplemented = nt_status::STATUS_NOT_IMPLEMENTED;

// LoadLibraryEx / LdrGetDllPath search flags (libloaderapi.h).
constexpr u32 kAlteredSearchPath = 0x00000008u;
constexpr u32 kSearchDllLoadDir = 0x00000100u;
constexpr u32 kSearchApplicationDir = 0x00000200u;
constexpr u32 kSearchUserDirs = 0x00000400u;
constexpr u32 kSearchSystem32 = 0x00000800u;
constexpr u32 kSearchDefaultDirs = 0x00001000u;
constexpr u32 kSafeCurrentDirs = 0x00002000u;
constexpr u32 kSearchSystem32NoForwarder = 0x00004000u;
constexpr u32 kSearchMask = kSearchDllLoadDir | kSearchApplicationDir | kSearchUserDirs |
                            kSearchSystem32 | kSearchDefaultDirs | kSearchSystem32NoForwarder;
constexpr u32 kDontResolveDllReferences = 0x00000001u;
constexpr u16 kImageFileExecutableImage = 0x0002;  // winnt.h IMAGE_FILE_EXECUTABLE_IMAGE

constexpr std::string_view kWindowsDir = "C:\\Windows";

/// Restores the caller's last error when a native returns.
class LastErrorGuard {
public:
    LastErrorGuard() : saved_(get_last_error()) {}
    ~LastErrorGuard() { set_last_error(saved_); }
    LastErrorGuard(const LastErrorGuard&) = delete;
    LastErrorGuard& operator=(const LastErrorGuard&) = delete;
private:
    u32 saved_;
};

void unimplemented_once(const char* api, const char* what) {
    static std::mutex mutex;
    static std::vector<std::string> seen;
    std::lock_guard<std::mutex> lock(mutex);
    std::string key = std::string(api) + ":" + what;
    if (std::find(seen.begin(), seen.end(), key) != seen.end()) return;
    seen.push_back(std::move(key));
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!%s: %s\n", api, what);
}

/// The fault Windows takes touching @p address; the status is what the
/// thunk returns when no CPU is attached to raise it.
void fault(Marshaler& m, bool write, GuestAddr address) {
    (void)m.raise_access_violation(write, address);
    m.set_return(kStatusAccessViolation);
}

bool is64(Marshaler& m) { return m.cpu_is_64bit(); }
u32 ptr_size(Marshaler& m) { return is64(m) ? 8u : 4u; }

/// A guest UNICODE_STRING / ANSI_STRING descriptor.
struct CountedString {
    u16 length{0};
    u16 maximum{0};
    GuestAddr buffer{0};
};

std::optional<CountedString> read_counted(Marshaler& m, GuestAddr at) {
    const auto length = m.read_u16(at);
    const auto maximum = m.read_u16(at + 2);
    const auto buffer = m.read_ptr(at + ptr_size(m));
    if (length.is_err() || maximum.is_err() || buffer.is_err()) return std::nullopt;
    return CountedString{length.value(), maximum.value(),
                         static_cast<GuestAddr>(buffer.value())};
}

/// @p units UTF-16 code units at @p buffer; nullopt and @p fault_at set on a
/// read fault.
std::optional<std::vector<u16>> read_units(Marshaler& m, GuestAddr buffer, usize units,
                                           GuestAddr& fault_at) {
    std::vector<u16> out(units);
    for (usize i = 0; i < units; ++i) {
        const auto unit = m.read_u16(buffer + i * 2);
        if (unit.is_err()) {
            fault_at = buffer + i * 2;
            return std::nullopt;
        }
        out[i] = unit.value();
    }
    return out;
}

/// A NUL-terminated PCWSTR; nullopt on a read fault (@p fault_at set).
std::optional<std::string> read_wide_z(Marshaler& m, GuestAddr at, GuestAddr& fault_at) {
    std::vector<u16> units;
    for (usize i = 0; i < 32768; ++i) {
        const auto unit = m.read_u16(at + i * 2);
        if (unit.is_err()) {
            fault_at = at + i * 2;
            return std::nullopt;
        }
        if (unit.value() == 0) break;
        units.push_back(unit.value());
    }
    return utf16_to_utf8(units.data(), static_cast<int>(units.size()));
}

std::string_view basename_of(std::string_view path) {
    const usize sep = path.find_last_of("\\/");
    return sep == std::string_view::npos ? path : path.substr(sep + 1);
}

/// The loader's name preprocessing (ldr_modules_probe GetDllHandle): a final
/// component with no '.' gains ".dll" ("ldrmod", "LdrMod"); trailing dots
/// are removed and suppress the default extension ("ldrmod.dll." and
/// "ldrmod.dll.." find ldrmod.dll, "ldrmod." finds nothing); trailing and
/// leading spaces are significant ("ldrmod.dll " finds nothing).
std::string apply_default_extension(std::string name) {
    if (!name.empty() && name.back() == '.') {
        while (!name.empty() && name.back() == '.') name.pop_back();
        return name;
    }
    if (basename_of(name).find('.') == std::string_view::npos) name += ".dll";
    return name;
}

std::vector<std::string> split_path_list(std::string_view list) {
    std::vector<std::string> out;
    while (!list.empty()) {
        const usize semicolon = list.find(';');
        std::string_view entry = list.substr(0, semicolon);
        list = semicolon == std::string_view::npos ? std::string_view{} : list.substr(semicolon + 1);
        if (!entry.empty()) out.emplace_back(entry);
    }
    return out;
}

std::string join_dir(std::string_view dir, std::string_view leaf) {
    std::string out(dir);
    if (!out.empty() && out.back() != '\\' && out.back() != '/') out.push_back('\\');
    out.append(leaf);
    return out;
}

/// The loaded module whose base is exactly @p base (0 is never a module).
const ModuleInfo* loaded_module_at(ModuleManager& mm, GuestAddr base) {
    if (base == 0 || (base & 3u) != 0 || mm.is_data_file_handle(base)) return nullptr;
    const ModuleInfo* info = mm.get_module_info_by_handle(base);
    if (info == nullptr || info->base_address != base || info->ref_count == 0) return nullptr;
    if (info->state != ModuleInfo::State::Loaded &&
        info->state != ModuleInfo::State::Initializing &&
        info->state != ModuleInfo::State::Mapping) {
        return nullptr;
    }
    return info;
}

std::string module_full_path(const ModuleInfo& info) {
    return info.path.empty() ? info.name : info.path;
}

// -----------------------------------------------------------------------------
// The DLL search path (LdrGetDllPath)
// -----------------------------------------------------------------------------

struct SearchPathResult {
    u32 status{kStatusSuccess};
    std::vector<std::string> entries;
    /// PATH, appended verbatim after the entries (standard order only).
    std::string path_variable;
};

/// LdrGetDllPath's composition (ldr_modules_probe GetDllPath and fault 58):
///  * SEARCH_DLL_LOAD_DIR with a relative name, or ALTERED_SEARCH_PATH with
///    any SEARCH_* bit (given or from SetDefaultDllDirectories), is
///    STATUS_INVALID_PARAMETER;
///  * SEARCH_* bits: DLL_LOAD_DIR (the name's directory), APPLICATION_DIR,
///    USER_DIRS (newest first), SYSTEM32 -- DEFAULT_DIRS is the last three,
///    SYSTEM32_NO_FORWARDER is SYSTEM32;
///  * any other bit but ALTERED_SEARCH_PATH / SAFE_CURRENT_DIRS yields an
///    empty path;
///  * otherwise the standard order: the application directory (the DLL's
///    own with ALTERED_SEARCH_PATH and a full path), the SetDllDirectory
///    directory, SYSTEM32, system, the Windows directory, "." unless a
///    SetDllDirectory value (even "") is set, then PATH.
SearchPathResult compose_search_path(ModuleManager& mm, std::string_view name, u32 flags) {
    SearchPathResult result;
    const bool absolute = is_absolute_windows_path(name);
    u32 search = flags & kSearchMask;
    if (search == 0 && (flags & ~(kAlteredSearchPath | kSafeCurrentDirs)) == 0) {
        search = mm.default_dll_directories() & kSearchMask;
    }
    if ((search & kSearchDllLoadDir) != 0 && !absolute) {
        result.status = kStatusInvalidParameter;
        return result;
    }
    if ((flags & kAlteredSearchPath) != 0 && search != 0) {
        result.status = kStatusInvalidParameter;
        return result;
    }
    const std::string app_dir = parent_windows_dir(mm.main_module_path());
    if (search != 0) {
        if ((search & kSearchDllLoadDir) != 0) result.entries.push_back(parent_windows_dir(name));
        if ((search & (kSearchApplicationDir | kSearchDefaultDirs)) != 0 && !app_dir.empty()) {
            result.entries.push_back(app_dir);
        }
        if ((search & (kSearchUserDirs | kSearchDefaultDirs)) != 0) {
            for (auto& [cookie, dir] : mm.user_dll_directories()) {
                (void)cookie;
                result.entries.push_back(dir);
            }
        }
        if ((search & (kSearchSystem32 | kSearchDefaultDirs | kSearchSystem32NoForwarder)) != 0) {
            result.entries.push_back(std::string(kWindowsDir) + "\\SYSTEM32");
        }
        return result;
    }
    if ((flags & ~(kAlteredSearchPath | kSafeCurrentDirs)) != 0) return result;  // empty

    const bool altered = (flags & kAlteredSearchPath) != 0 && absolute;
    const std::string first = altered ? parent_windows_dir(name) : app_dir;
    if (!first.empty()) result.entries.push_back(first);
    const auto dll_directory = mm.dll_directory();
    if (dll_directory.has_value() && !dll_directory->empty()) result.entries.push_back(*dll_directory);
    result.entries.push_back(std::string(kWindowsDir) + "\\SYSTEM32");
    result.entries.push_back(std::string(kWindowsDir) + "\\system");
    result.entries.emplace_back(kWindowsDir);
    if (!dll_directory.has_value()) result.entries.emplace_back(".");
    result.path_variable = mm.path_variable();
    return result;
}

std::string join_search_path(const SearchPathResult& path) {
    std::string out;
    for (const std::string& entry : path.entries) {
        if (!out.empty()) out.push_back(';');
        out += entry;
    }
    if (!path.path_variable.empty()) {
        if (!out.empty()) out.push_back(';');
        out += path.path_variable;
    }
    return out;
}

/// Directories a relative name with a separator is resolved against.
std::vector<std::string> default_search_dirs(ModuleManager& mm) {
    SearchPathResult path = compose_search_path(mm, {}, 0);
    std::vector<std::string> dirs = std::move(path.entries);
    for (auto& entry : split_path_list(path.path_variable)) dirs.push_back(std::move(entry));
    for (std::string& dir : dirs) {
        if (dir == ".") dir = mm.current_directory();
    }
    return dirs;
}

/// Paths LdrGetDllPath handed out, released by RtlReleasePath. Keyed by the
/// guest memory that holds them (each test or process has its own).
struct PathAllocation {
    GuestMemory* memory;
    GuestAddr address;
    usize size;
};
std::mutex g_path_mutex;
std::vector<PathAllocation> g_paths;

GuestAddr allocate_path(GuestMemory& memory, const std::vector<u16>& units) {
    const usize bytes = (units.size() + 1) * sizeof(u16);
    const usize size = (bytes + 0xFFFu) & ~usize{0xFFFu};
    const GuestAddr at = memory.find_free_gap(0x68000000ull, size);
    if (at == 0 || memory.map_region(at, size, MemoryProtection::ReadWrite).is_err()) return 0;
    for (usize i = 0; i < units.size(); ++i) (void)memory.write_u16(at + i * 2, units[i]);
    (void)memory.write_u16(at + units.size() * 2, 0);
    std::lock_guard<std::mutex> lock(g_path_mutex);
    g_paths.push_back({&memory, at, size});
    return at;
}

void release_path(GuestMemory& memory, GuestAddr at) {
    std::optional<PathAllocation> found;
    {
        std::lock_guard<std::mutex> lock(g_path_mutex);
        auto it = std::find_if(g_paths.begin(), g_paths.end(), [&](const PathAllocation& a) {
            return a.memory == &memory && a.address == at;
        });
        if (it == g_paths.end()) return;
        found = *it;
        g_paths.erase(it);
    }
    (void)memory.unmap_region(found->address, found->size);
}

// -----------------------------------------------------------------------------
// Finding a loaded module by name (LdrGetDllHandle)
// -----------------------------------------------------------------------------

/// A loaded module whose BaseDllName is @p base_name (case-insensitive).
GuestAddr find_by_base_name(ModuleManager& mm, std::string_view base_name) {
    for (const auto& module : mm.snapshot_loaded_modules().modules) {
        if (ascii_iequals(basename_of(module.path), base_name)) return module.base;
    }
    // A module still initializing (its DllMain is running) is visible too.
    const GuestAddr base = mm.get_module_handle(base_name);
    if (const ModuleInfo* info = loaded_module_at(mm, base);
        info != nullptr && ascii_iequals(basename_of(module_full_path(*info)), base_name)) {
        return base;
    }
    return 0;
}

GuestAddr find_by_full_path(ModuleManager& mm, std::string_view path) {
    if (const GuestAddr base = mm.get_module_handle(path); loaded_module_at(mm, base)) return base;
    // A 32-bit process sees System32 and SysWOW64 as one directory
    // (ldr_modules_probe x86 "k32_syswow64" finds kernel32; x64 does not).
    if (!mm.is_64bit_process()) {
        const std::string key = normalize_path_key(path);
        for (const auto& [from, to] : {std::pair<std::string_view, std::string_view>{
                                           "c:\\windows\\syswow64\\", "C:\\Windows\\System32\\"},
                                       {"c:\\windows\\system32\\", "C:\\Windows\\SysWOW64\\"}}) {
            if (key.rfind(from, 0) == 0) {
                const std::string other = std::string(to) + std::string(path.substr(from.size()));
                if (const GuestAddr base = mm.get_module_handle(other); loaded_module_at(mm, base)) {
                    return base;
                }
            }
        }
    }
    return 0;
}

GuestAddr find_loaded_dll(ModuleManager& mm, std::string_view raw_name,
                          const std::vector<std::string>& search_dirs) {
    if (raw_name.empty()) return 0;
    const std::string name = apply_default_extension(std::string(raw_name));
    if (name.empty()) return 0;
    if (is_absolute_windows_path(name)) return find_by_full_path(mm, name);
    if (name.find_first_of("\\/:") != std::string::npos) {
        // A relative path is found along the search path ("sub\x.dll" is
        // the module loaded from <dir>\sub\x.dll, ".\ldrmod.dll" the one in
        // the application directory).
        for (const std::string& dir : search_dirs) {
            if (const GuestAddr base = find_by_full_path(mm, join_dir(dir, name))) return base;
        }
        return 0;
    }
    if (const GuestAddr base = find_by_base_name(mm, name)) return base;
    // An API set names its host ("api-ms-win-core-synch-l1-2-0" ->
    // kernelbase), whatever extension it was given.
    if (pe::resolve_api_set(name) != name) {
        const GuestAddr base = mm.get_module_handle(name);
        if (loaded_module_at(mm, base) != nullptr) return base;
    }
    return 0;
}

/// GetModuleHandleEx-style reference: +1, or pinned (LoadCount -1).
bool add_reference(ModuleManager& mm, GuestAddr base, bool pin) {
    if (loaded_module_at(mm, base) == nullptr) return false;
    return mm.acquire_module_reference(base, pin);
}

/// Read a UNICODE_STRING module name with LdrGetDllHandle's validation.
/// Returns nullopt when it already set the return (fault or invalid).
std::optional<std::string> read_module_name(Marshaler& m, GuestAddr name_us) {
    const auto us = read_counted(m, name_us);
    if (!us) {
        fault(m, false, name_us);
        return std::nullopt;
    }
    if ((us->length & 1u) != 0 || us->length > us->maximum ||
        (us->buffer == 0 && us->length != 0)) {
        m.set_return(kStatusInvalidParameter);
        return std::nullopt;
    }
    GuestAddr fault_at = 0;
    const auto units = read_units(m, us->buffer, us->length / 2u, fault_at);
    if (!units) {
        fault(m, false, fault_at);
        return std::nullopt;
    }
    return utf16_to_utf8(units->data(), static_cast<int>(units->size()));
}

// -----------------------------------------------------------------------------
// The guest loader lists
// -----------------------------------------------------------------------------

std::vector<GuestAddr> load_order_entries(GuestMemory& memory, GuestAddr peb, bool is_64bit) {
    const auto& o = pe::ldr_entry_offsets(is_64bit);
    const auto read_ptr = [&](GuestAddr at) -> GuestAddr {
        return is_64bit ? memory.read_u64(at).value_or(0) : memory.read_u32(at).value_or(0);
    };
    std::vector<GuestAddr> out;
    const GuestAddr ldr = read_ptr(peb + o.peb_ldr);
    if (ldr == 0) return out;
    const GuestAddr head = ldr + o.load_order_head;
    for (GuestAddr link = read_ptr(head); link != head && link != 0 && out.size() < 65536;
         link = read_ptr(link)) {
        out.push_back(link);  // InLoadOrderLinks is the entry's first field
    }
    return out;
}

bool require_peb(ModuleManager& mm, const char* api) {
    if (mm.main_peb() != 0) return true;
    unimplemented_once(api, "no PEB loader lists in this process");
    return false;
}

// -----------------------------------------------------------------------------
// LdrLoadDll
// -----------------------------------------------------------------------------

/// STATUS for a failed load of a file that exists but is not a usable image:
/// no "MZ" is STATUS_INVALID_IMAGE_NOT_MZ, an MZ stub without a PE header
/// STATUS_INVALID_IMAGE_PROTECT, a real PE (wrong machine) STATUS_INVALID_
/// IMAGE_FORMAT (ldr_modules_probe bad_image / fault 61).
u32 classify_bad_image(capsule::Vfs* vfs, std::string_view path) {
    if (vfs == nullptr || path.empty()) return kStatusInvalidImageFormat;
    auto handle = vfs->open(path, capsule::AccessMode::Read, capsule::ShareMode::All,
                            capsule::CreationDisposition::OpenExisting);
    if (handle.is_err()) return kStatusInvalidImageFormat;
    std::array<u8, 0x400> head{};
    const auto got = vfs->read(handle.value(), std::span<u8>(head));
    (void)vfs->close(handle.value());
    const usize n = got.is_ok() ? got.value() : 0;
    if (n < 2 || head[0] != 'M' || head[1] != 'Z') return kStatusInvalidImageNotMz;
    if (n < 0x40) return kStatusInvalidImageProtect;
    const u32 lfanew = static_cast<u32>(head[0x3C]) | (static_cast<u32>(head[0x3D]) << 8) |
                       (static_cast<u32>(head[0x3E]) << 16) | (static_cast<u32>(head[0x3F]) << 24);
    if (lfanew + 4 > n || head[lfanew] != 'P' || head[lfanew + 1] != 'E' ||
        head[lfanew + 2] != 0 || head[lfanew + 3] != 0) {
        return kStatusInvalidImageProtect;
    }
    return kStatusInvalidImageFormat;
}

/// The NTSTATUS behind the Win32 error ModuleManager::load_library set
/// (RtlNtStatusToDosError run backwards for the loader's statuses).
u32 load_failure_status(u32 error, capsule::Vfs* vfs, std::string_view path) {
    switch (error) {
    case error_codes::ERROR_BAD_EXE_FORMAT: return classify_bad_image(vfs, path);
    case error_codes::ERROR_DLL_INIT_FAILED: return kStatusDllInitFailed;
    case error_codes::ERROR_PROC_NOT_FOUND: return kStatusEntrypointNotFound;
    case 182u /* ERROR_INVALID_ORDINAL */: return kStatusOrdinalNotFound;
    case error_codes::ERROR_INVALID_PARAMETER: return kStatusInvalidParameter;
    case error_codes::ERROR_NOT_ENOUGH_MEMORY: return kStatusNoMemory;
    case 14001u /* ERROR_SXS_CANT_GEN_ACTCTX */: return kStatusSxsCantGenActCtx;
    default: return kStatusDllNotFound;
    }
}

bool file_exists(capsule::Vfs* vfs, std::string_view path) {
    return vfs != nullptr && vfs->stat(path).is_ok();
}

bool is_system_directory(std::string_view dir) {
    std::string key = normalize_path_key(dir);
    while (!key.empty() && key.back() == '\\') key.pop_back();
    return key == "c:\\windows\\system32" || key == "c:\\windows\\syswow64";
}

}  // namespace

// =============================================================================
// LdrLoadDll
// =============================================================================

void ntdll::ldr_load_dll(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const GuestAddr dll_path = m.arg_ptr(0);
    const GuestAddr characteristics = m.arg_ptr(1);
    const GuestAddr name_us = m.arg_ptr(2);
    const GuestAddr handle_out = m.arg_ptr(3);
    ModuleManager* mm = mgr.module_manager();

    // A NULL name or handle pointer faults (fault 24 / 25).
    const auto name = read_module_name(m, name_us);
    if (!name) return;
    if (m.read_ptr(handle_out).is_err()) {
        fault(m, true, handle_out);
        return;
    }
    if (mm == nullptr) {
        unimplemented_once("LdrLoadDll", "no module manager");
        m.set_return(kStatusNotImplemented);
        return;
    }

    u32 flags = 0;
    if (characteristics != 0) {
        const auto value = m.read_u32(characteristics);
        if (value.is_err()) {
            fault(m, false, characteristics);
            return;
        }
        // IMAGE_FILE_EXECUTABLE_IMAGE is DONT_RESOLVE_DLL_REFERENCES: no
        // DllMain (ldr_modules_probe chars_exec_image); other bits are ignored
        // and the value is left as it was.
        if ((value.value() & kImageFileExecutableImage) != 0) flags |= kDontResolveDllReferences;
    }

    const auto finish = [&](GuestAddr base, u32 failure) {
        if (base == 0) {
            m.set_return(failure);
            return;
        }
        (void)m.write_ptr(handle_out, base);
        m.set_return(kStatusSuccess);
    };

    // An empty name finds nothing (ldr_modules_probe "LoadDll empty").
    if (name->empty()) {
        finish(0, kStatusDllNotFound);
        return;
    }

    // A loaded module of that name gains a reference, whatever the search
    // path (fault 62 "loaded_badpath"; "LoadDll loaded" lc 8->9; the process
    // image itself: "exe_self").
    std::vector<std::string> dirs;
    const bool explicit_list = dll_path != 0 && (dll_path & 1u) == 0;
    if (explicit_list) {
        GuestAddr fault_at = 0;
        const auto list = read_wide_z(m, dll_path, fault_at);
        if (!list) {
            fault(m, false, fault_at);
            return;
        }
        dirs = split_path_list(*list);
    } else {
        dirs = default_search_dirs(*mm);
    }
    if (const GuestAddr loaded = find_loaded_dll(*mm, *name, dirs); loaded != 0) {
        finish(add_reference(*mm, loaded, false) ? loaded : 0, kStatusDllNotFound);
        return;
    }

    if (dll_path != 0 && (dll_path & 1u) != 0) {
        // Kernelbase passes LoadLibraryEx search flags as (flags | 1).
        flags |= static_cast<u32>(dll_path) & ~1u;
    }

    const std::string with_ext = apply_default_extension(*name);
    std::string attempted;
    GuestAddr base = 0;
    if (explicit_list && !is_absolute_windows_path(with_ext)) {
        // Only the given directories are searched (ldr_modules_probe
        // searchpath_sub / searchpath_multi; fault 62 version_badpath).
        for (const std::string& dir : dirs) {
            const std::string candidate = join_dir(dir, with_ext);
            if (file_exists(mgr.vfs(), candidate)) {
                attempted = candidate;
                base = mm->load_library(candidate, flags);
                break;
            }
            // A system DLL Vitreo provides without a file in the system
            // directory is still found there.
            if (is_system_directory(dir) && with_ext.find_first_of("\\/") == std::string::npos &&
                mm->registry().has_dll(with_ext)) {
                base = mm->load_library(with_ext, flags);
                break;
            }
        }
        if (base == 0 && attempted.empty()) {
            finish(0, kStatusDllNotFound);
            return;
        }
    } else {
        if (is_absolute_windows_path(with_ext)) attempted = with_ext;
        base = mm->load_library(with_ext, flags);
    }
    u32 failure = base == 0 ? load_failure_status(get_last_error(), mgr.vfs(), attempted)
                            : kStatusSuccess;
    // A file that is there but no image is reported by what is wrong with
    // it, whatever the loader's own error (ldr_modules_probe bad_image,
    // fault 61 bad_mz); a valid image that failed stays as reported.
    if (failure == kStatusDllNotFound && file_exists(mgr.vfs(), attempted)) {
        const u32 image = classify_bad_image(mgr.vfs(), attempted);
        if (image != kStatusInvalidImageFormat) failure = image;
    }
    finish(base, failure);
}

// =============================================================================
// LdrGetProcedureAddress (and Ex / ForCaller)
// =============================================================================

void ntdll::ldr_get_procedure_address(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const GuestAddr module = m.arg_ptr(0);
    const GuestAddr name_as = m.arg_ptr(1);
    const u32 ordinal = static_cast<u32>(m.arg(2));
    const GuestAddr out = m.arg_ptr(3);
    ModuleManager* mm = mgr.module_manager();

    // The result is cleared first, so a NULL pointer faults and every
    // failure leaves NULL (ldr_modules_probe GPA *, fault 17 / 18).
    if (m.write_ptr(out, 0).is_err()) {
        fault(m, true, out);
        return;
    }
    if (mm == nullptr || loaded_module_at(*mm, module) == nullptr) {
        // NULL, an address inside an image, a data-file mapping: not a module.
        m.set_return(kStatusDllNotFound);
        return;
    }

    GuestAddr address = 0;
    if (name_as != 0) {
        const auto as = read_counted(m, name_as);
        if (!as) {
            fault(m, false, name_as);
            return;
        }
        std::string name(as->length, '\0');
        for (u16 i = 0; i < as->length; ++i) {
            const auto c = m.read_u8(as->buffer + i);
            if (c.is_err()) {
                fault(m, false, as->buffer + i);
                return;
            }
            name[i] = static_cast<char>(c.value());
        }
        // The counted length is the name (ProbeFuncXYZ with Length 9 is
        // ProbeFunc); matching is case-sensitive; an empty name exports
        // nothing. A name always wins over the ordinal.
        if (!name.empty()) address = mm->get_proc_address(module, name);
        if (address == 0) {
            m.set_return(kStatusEntrypointNotFound);
            return;
        }
    } else {
        if (ordinal == 0) {
            m.set_return(kStatusInvalidParameter);
            return;
        }
        // Not truncated to 16 bits: 0x10001 is not ordinal 1.
        if (ordinal <= 0xFFFFu) {
            address = mm->get_proc_address_by_ordinal(module, static_cast<u16>(ordinal));
        }
        if (address == 0) {
            m.set_return(kStatusOrdinalNotFound);
            return;
        }
    }
    (void)m.write_ptr(out, address);
    m.set_return(kStatusSuccess);
}

// =============================================================================
// Registration
// =============================================================================

namespace {

void get_dll_handle_ex(Marshaler& m, NtdllExtManager& mgr, u32 flags, GuestAddr dll_path,
                       GuestAddr name_us, GuestAddr out) {
    // Flags: 1 UNCHANGED_REFCOUNT, 2 PIN, 4 accepted and ignored; 1|2 and
    // any other bit are STATUS_INVALID_PARAMETER, before anything else
    // (ldr_modules_probe GetDllHandleEx, fault 59).
    if ((flags & ~7u) != 0 || (flags & 3u) == 3u || out == 0) {
        m.set_return(kStatusInvalidParameter);
        return;
    }
    const auto name = read_module_name(m, name_us);
    if (!name) return;
    ModuleManager* mm = mgr.module_manager();
    if (mm == nullptr) {
        m.set_return(kStatusDllNotFound);
        return;
    }
    std::vector<std::string> dirs;
    if (dll_path != 0 && (dll_path & 1u) == 0) {
        GuestAddr fault_at = 0;
        const auto list = read_wide_z(m, dll_path, fault_at);
        if (!list) {
            fault(m, false, fault_at);
            return;
        }
        dirs = split_path_list(*list);
    } else {
        dirs = default_search_dirs(*mm);
    }
    // DllPath does not hide a module loaded elsewhere; DllCharacteristics
    // is not read (ldr_modules_probe dllpath / chars2 / charsff).
    GuestAddr base = find_loaded_dll(*mm, *name, dirs);
    if (base != 0 && (flags & 1u) == 0 && !add_reference(*mm, base, (flags & 2u) != 0)) base = 0;
    if (base == 0) {
        m.set_return(kStatusDllNotFound);
        return;
    }
    if (m.write_ptr(out, base).is_err()) {
        fault(m, true, out);
        return;
    }
    m.set_return(kStatusSuccess);
}

/// Copy @p value into a caller UNICODE_STRING the way LdrGetDllFullName does:
/// min(Length, MaximumLength) bytes, a NUL when there is room past it,
/// Length = bytes copied, STATUS_BUFFER_TOO_SMALL when truncated.
void copy_to_unicode_string(Marshaler& m, GuestAddr us_at, const CountedString& us,
                            const std::vector<u16>& value) {
    const usize bytes = value.size() * 2;
    const usize copy = std::min<usize>(bytes, us.maximum) & ~usize{1};
    for (usize i = 0; i < copy / 2; ++i) {
        if (m.write_u16(us.buffer + i * 2, value[i]).is_err()) {
            fault(m, true, us.buffer + i * 2);
            return;
        }
    }
    if (us.maximum >= bytes + 2) (void)m.write_u16(us.buffer + bytes, 0);
    (void)m.write_u16(us_at, static_cast<u16>(copy));
    m.set_return(us.maximum < bytes ? kStatusBufferTooSmall : kStatusSuccess);
}

bool absolute_directory_name(std::string_view path) {
    if (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':' &&
        (path[2] == '\\' || path[2] == '/')) {
        return true;
    }
    return path.size() >= 2 && (path[0] == '\\' || path[0] == '/') &&
           (path[1] == '\\' || path[1] == '/');
}

void query_process_module_information(Marshaler& m, NtdllExtManager& mgr) {
    const GuestAddr buffer = m.arg_ptr(0);
    const u32 size = static_cast<u32>(m.arg(1));
    const GuestAddr returned = m.arg_ptr(2);
    ModuleManager* mm = mgr.module_manager();
    if (mm == nullptr || !require_peb(*mm, "LdrQueryProcessModuleInformation")) {
        m.set_return(kStatusNotImplemented);
        return;
    }
    const bool b64 = is64(m);
    GuestMemory& memory = m.memory();
    const auto& o = pe::ldr_entry_offsets(b64);
    const auto read_ptr = [&](GuestAddr at) -> GuestAddr {
        return b64 ? memory.read_u64(at).value_or(0) : memory.read_u32(at).value_or(0);
    };
    // RTL_PROCESS_MODULES: ULONG NumberOfModules, then pointer-aligned
    // RTL_PROCESS_MODULE_INFORMATION records of 0x128 (x64) / 0x11C (x86)
    // bytes (ldr_modules_probe "Query layout").
    const u32 header = b64 ? 8u : 4u;
    const u32 record = b64 ? 0x128u : 0x11Cu;
    const u32 ps = b64 ? 8u : 4u;
    const std::vector<GuestAddr> entries = load_order_entries(memory, mm->main_peb(), b64);
    const u32 count = static_cast<u32>(entries.size());
    const u32 needed = header + count * record;

    if (returned != 0 && m.write_u32(returned, needed).is_err()) {
        fault(m, true, returned);
        return;
    }
    if (buffer == 0 && size != 0) {
        fault(m, true, 0);
        return;
    }
    // NumberOfModules is written once the header fits: 0 until a record
    // fits, then the total even when the buffer holds fewer (fault 57).
    if (size >= header && m.write_u32(buffer, size >= header + record ? count : 0).is_err()) {
        fault(m, true, buffer);
        return;
    }

    std::vector<GuestAddr> init_links;
    {
        const GuestAddr ldr = read_ptr(mm->main_peb() + o.peb_ldr);
        const GuestAddr head = ldr + o.init_order_head;
        for (GuestAddr link = read_ptr(head); ldr != 0 && link != head && link != 0 &&
                                              init_links.size() < 65536;
             link = read_ptr(link)) {
            init_links.push_back(link);
        }
    }
    for (u32 i = 0; i < count && header + (i + 1) * record <= size; ++i) {
        const GuestAddr entry = entries[i];
        const GuestAddr out = buffer + header + i * record;
        // Section, MappedBase and LoadOrderIndex are never written, and
        // InitOrderIndex is ADDED to: the steps along the initialization
        // order list to this module, or its whole length for one not on it
        // (the image). ldr_modules_probe "Query ccfill": 0xCCCC + n.
        const u32 init_pos = [&] {
            for (usize k = 0; k < init_links.size(); ++k) {
                if (init_links[k] == entry + o.init_links) return static_cast<u32>(k + 1);
            }
            return static_cast<u32>(init_links.size());
        }();
        const u16 init_index =
            static_cast<u16>(memory.read_u16(out + 3 * ps + 10).value_or(0) + init_pos);
        const GuestAddr ddag = read_ptr(entry + o.ddag_node);
        const u32 load_count = ddag != 0 ? memory.read_u32(ddag + o.ddag_load_count).value_or(0) : 0;

        // FullPathName: the FullDllName in the ANSI code page, NUL-terminated
        // within 256 bytes; OffsetToFileName indexes the base name in it.
        const u16 name_len = memory.read_u16(entry + o.full_name).value_or(0);
        const GuestAddr name_buf = read_ptr(entry + o.full_name + ps);
        std::string ansi;
        for (u16 k = 0; k < name_len / 2 && ansi.size() < 255; ++k) {
            const u16 unit = memory.read_u16(name_buf + k * 2u).value_or('?');
            ansi.push_back(unit < 0x80 ? static_cast<char>(unit) : '?');
        }
        const usize sep = ansi.find_last_of('\\');
        const u16 file_offset = sep == std::string::npos ? 0 : static_cast<u16>(sep + 1);

        bool ok = m.write_ptr(out + 2 * ps, read_ptr(entry + o.dll_base)).is_ok();
        ok = ok && m.write_u32(out + 3 * ps, memory.read_u32(entry + o.size_of_image).value_or(0)).is_ok();
        ok = ok && m.write_u32(out + 3 * ps + 4, memory.read_u32(entry + o.flags).value_or(0)).is_ok();
        ok = ok && m.write_u16(out + 3 * ps + 10, init_index).is_ok();
        ok = ok && m.write_u16(out + 3 * ps + 12, static_cast<u16>(load_count)).is_ok();
        ok = ok && m.write_u16(out + 3 * ps + 14, file_offset).is_ok();
        for (usize k = 0; ok && k <= ansi.size(); ++k) {
            ok = m.write_u8(out + 3 * ps + 16 + k, k < ansi.size() ? static_cast<u8>(ansi[k]) : 0).is_ok();
        }
        if (!ok) {
            fault(m, true, out);
            return;
        }
    }
    m.set_return(size >= needed ? kStatusSuccess : kStatusInfoLengthMismatch);
}

void enumerate_loaded_modules(Marshaler& m, NtdllExtManager& mgr) {
    const u32 flags = static_cast<u32>(m.arg(0));
    const GuestAddr callback = m.arg_ptr(1);
    const GuestAddr context = m.arg_ptr(2);
    // Flags are reserved and the callback required (Enum flags2, fault 8).
    if (flags != 0 || callback == 0) {
        m.set_return(kStatusInvalidParameter);
        return;
    }
    ModuleManager* mm = mgr.module_manager();
    if (mm == nullptr || !require_peb(*mm, "LdrEnumerateLoadedModules")) {
        m.set_return(kStatusNotImplemented);
        return;
    }
    const auto& call = mm->guest_call();
    if (!call) {
        unimplemented_once("LdrEnumerateLoadedModules", "no guest-call path to run the callback");
        m.set_return(kStatusNotImplemented);
        return;
    }
    const bool b64 = is64(m);
    GuestMemory& memory = m.memory();
    // The callback receives a pointer to its stop flag (FALSE on entry).
    const GuestAddr stop = memory.find_free_gap(0x68000000ull, 0x1000);
    if (stop == 0 || memory.map_region(stop, 0x1000, MemoryProtection::ReadWrite).is_err()) {
        m.set_return(kStatusNoMemory);
        return;
    }
    // Every entry in load order, the real LDR_DATA_TABLE_ENTRY each time
    // (ldr_modules_probe "Enum all": load_order=1, calls == peb_count).
    for (const GuestAddr entry : load_order_entries(memory, mm->main_peb(), b64)) {
        (void)memory.write_u8(stop, 0);
        const u64 args[3] = {entry, context, stop};
        (void)call(callback, args, 3, b64);
        if (memory.read_u8(stop).value_or(0) != 0) break;
    }
    (void)memory.unmap_region(stop, 0x1000);
    m.set_return(kStatusSuccess);
}

// NTSTATUS LdrGetDllHandle(PWSTR DllPath, PULONG DllCharacteristics,
//                          PUNICODE_STRING DllName, PVOID* DllHandle):
// LdrGetDllHandleEx(UNCHANGED_REFCOUNT, ...).
void ntdll_LdrGetDllHandle(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    get_dll_handle_ex(m, mgr, 1u, m.arg_ptr(0), m.arg_ptr(2), m.arg_ptr(3));
}

// NTSTATUS LdrGetDllHandleEx(ULONG Flags, PWSTR DllPath,
//     PULONG DllCharacteristics, PUNICODE_STRING DllName, PVOID* DllHandle)
void ntdll_LdrGetDllHandleEx(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    get_dll_handle_ex(m, mgr, static_cast<u32>(m.arg(0)), m.arg_ptr(1), m.arg_ptr(3),
                      m.arg_ptr(4));
}

// NTSTATUS LdrGetDllHandleByMapping(PVOID BaseAddress, PVOID* DllHandle).
// NULL is STATUS_INVALID_PARAMETER; a base of no image (an address inside
// one, a heap block) STATUS_INVALID_IMAGE_FORMAT; an image the loader
// does not list (AS_IMAGE_RESOURCE) STATUS_DLL_NOT_FOUND; an unmapped
// address faults. A hit takes a reference (ByMapping lc_delta=1).
void ntdll_LdrGetDllHandleByMapping(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const GuestAddr base = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    ModuleManager* mm = mgr.module_manager();
    if (base == 0) {
        m.set_return(kStatusInvalidParameter);
        return;
    }
    if (mm != nullptr && loaded_module_at(*mm, base) != nullptr) {
        if (m.read_ptr(out).is_err()) {
            fault(m, true, out);
            return;
        }
        if (!add_reference(*mm, base, false)) {
            m.set_return(kStatusDllNotFound);
            return;
        }
        (void)m.write_ptr(out, base);
        m.set_return(kStatusSuccess);
        return;
    }
    const auto mz = m.read_u16(base);
    if (mz.is_err()) {
        fault(m, false, base);
        return;
    }
    const auto lfanew = m.read_u32(base + 0x3C);
    const auto signature = lfanew.is_ok() ? m.read_u32(base + lfanew.value()) : lfanew;
    if (mz.value() != 0x5A4D || signature.is_err() || signature.value() != 0x00004550u) {
        m.set_return(kStatusInvalidImageFormat);
        return;
    }
    m.set_return(kStatusDllNotFound);
}

// NTSTATUS LdrGetDllHandleByName(PUNICODE_STRING BaseDllName,
//     PUNICODE_STRING FullDllName, PVOID* DllHandle). Exact names: no
// default extension, no API-set mapping; both given must name one module;
// a hit takes a reference (ByName *).
void ntdll_LdrGetDllHandleByName(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const GuestAddr base_us = m.arg_ptr(0);
    const GuestAddr full_us = m.arg_ptr(1);
    const GuestAddr out = m.arg_ptr(2);
    if (base_us == 0 && full_us == 0) {  // fault 38 / 45
        fault(m, false, 0);
        return;
    }
    std::optional<std::string> base_name;
    std::optional<std::string> full_name;
    for (const auto& [at, target] : {std::pair{base_us, &base_name}, std::pair{full_us, &full_name}}) {
        if (at == 0) continue;
        const auto us = read_counted(m, at);
        if (!us) {
            fault(m, false, at);
            return;
        }
        GuestAddr fault_at = 0;
        const auto units = read_units(m, us->buffer, us->length / 2u, fault_at);
        if (!units) {
            fault(m, false, fault_at);
            return;
        }
        *target = utf16_to_utf8(units->data(), static_cast<int>(units->size()));
    }
    ModuleManager* mm = mgr.module_manager();
    GuestAddr found = 0;
    if (mm != nullptr) {
        for (const auto& module : mm->snapshot_loaded_modules().modules) {
            if (base_name && (base_name->empty() || !ascii_iequals(basename_of(module.path), *base_name))) continue;
            if (full_name && (full_name->empty() ||
                              normalize_path_key(module.path) != normalize_path_key(*full_name))) {
                continue;
            }
            found = module.base;
            break;
        }
    }
    if (found == 0) {
        m.set_return(kStatusDllNotFound);
        return;
    }
    if (m.read_ptr(out).is_err()) {
        fault(m, true, out);
        return;
    }
    if (!add_reference(*mm, found, false)) {
        m.set_return(kStatusDllNotFound);
        return;
    }
    (void)m.write_ptr(out, found);
    m.set_return(kStatusSuccess);
}

// NTSTATUS LdrGetDllFullName(PVOID DllHandle, PUNICODE_STRING FullDllName).
// NULL is the process image; anything but a module base is
// STATUS_DLL_NOT_FOUND with the string untouched.
void ntdll_LdrGetDllFullName(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    GuestAddr handle = m.arg_ptr(0);
    const GuestAddr us_at = m.arg_ptr(1);
    const auto us = read_counted(m, us_at);
    if (!us) {
        fault(m, false, us_at);
        return;
    }
    ModuleManager* mm = mgr.module_manager();
    if (mm != nullptr && handle == 0) handle = mm->main_module_base();
    const ModuleInfo* info = mm != nullptr ? loaded_module_at(*mm, handle) : nullptr;
    if (info == nullptr) {
        m.set_return(kStatusDllNotFound);
        return;
    }
    copy_to_unicode_string(m, us_at, *us, utf8_to_utf16(module_full_path(*info)));
}

// NTSTATUS LdrAddRefDll(ULONG Flags, PVOID DllHandle). Flags: 1 PIN
// (LoadCount -1, ObsoleteLoadCount 0xFFFF); any other bit is
// STATUS_INVALID_PARAMETER before the handle is looked at. A pinned or
// startup module succeeds unchanged.
void ntdll_LdrAddRefDll(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const u32 flags = static_cast<u32>(m.arg(0));
    const GuestAddr handle = m.arg_ptr(1);
    if ((flags & ~1u) != 0) {
        m.set_return(kStatusInvalidParameter);
        return;
    }
    ModuleManager* mm = mgr.module_manager();
    m.set_return(mm != nullptr && add_reference(*mm, handle, (flags & 1u) != 0)
                     ? kStatusSuccess : kStatusDllNotFound);
}

// NTSTATUS LdrUnloadDll(PVOID DllHandle). Anything but a module base
// (NULL included) is STATUS_DLL_NOT_FOUND; a pinned or startup module
// succeeds and stays; the last reference runs DLL_PROCESS_DETACH.
void ntdll_LdrUnloadDll(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const GuestAddr handle = m.arg_ptr(0);
    ModuleManager* mm = mgr.module_manager();
    if (mm == nullptr || loaded_module_at(*mm, handle) == nullptr) {
        m.set_return(kStatusDllNotFound);
        return;
    }
    m.set_return(mm->free_library(handle) ? kStatusSuccess : kStatusDllNotFound);
}

// NTSTATUS LdrFindEntryForAddress(PVOID Address, PLDR_DATA_TABLE_ENTRY*).
// [DllBase, DllBase + SizeOfImage); a miss leaves the output untouched.
void ntdll_LdrFindEntryForAddress(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const GuestAddr address = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    ModuleManager* mm = mgr.module_manager();
    const auto hit = mm != nullptr ? mm->module_for_address(address) : ModuleManager::ModuleAtAddr{};
    const GuestAddr entry =
        hit.info != nullptr && mm->main_peb() != 0
            ? pe::find_peb_loader_entry(m.memory(), mm->main_peb(), is64(m), hit.info->base_address)
            : 0;
    if (entry == 0) {
        m.set_return(kStatusDllNotFound);
        return;
    }
    if (m.write_ptr(out, entry).is_err()) {
        fault(m, true, out);
        return;
    }
    m.set_return(kStatusSuccess);
}

// NTSTATUS LdrEnumerateLoadedModules(ULONG Flags, PLDR_ENUM_CALLBACK
//     Callback, PVOID Context); callback(entry, context, &stop).
void ntdll_LdrEnumerateLoadedModules(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    enumerate_loaded_modules(m, mgr);
}

// NTSTATUS LdrDisableThreadCalloutsForDll(PVOID DllHandle). A module with
// static TLS succeeds without effect (Disable tls flags_added=0x0).
void ntdll_LdrDisableThreadCalloutsForDll(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const GuestAddr handle = m.arg_ptr(0);
    ModuleManager* mm = mgr.module_manager();
    if (mm == nullptr || loaded_module_at(*mm, handle) == nullptr) {
        m.set_return(kStatusDllNotFound);
        return;
    }
    m.set_return(mm->disable_thread_library_calls(handle) ? kStatusSuccess : kStatusDllNotFound);
}

// NTSTATUS LdrGetDllDirectory(PUNICODE_STRING DllDirectory). Success
// copies the directory and a NUL (Length excludes it); a buffer short of
// the NUL is STATUS_BUFFER_TOO_SMALL with Length = the bytes needed
// including the NUL and, when it holds a unit, an empty string written.
void ntdll_LdrGetDllDirectory(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const GuestAddr us_at = m.arg_ptr(0);
    const auto us = read_counted(m, us_at);
    if (!us) {
        fault(m, false, us_at);
        return;
    }
    ModuleManager* mm = mgr.module_manager();
    const auto directory = mm != nullptr ? mm->dll_directory() : std::nullopt;
    const std::vector<u16> value = utf8_to_utf16(directory.value_or(std::string{}));
    const usize needed = (value.size() + 1) * 2;
    if (us->maximum < needed) {
        if (us->maximum >= 2 && m.write_u16(us->buffer, 0).is_err()) {
            fault(m, true, us->buffer);
            return;
        }
        (void)m.write_u16(us_at, static_cast<u16>(needed));
        m.set_return(kStatusBufferTooSmall);
        return;
    }
    for (usize i = 0; i <= value.size(); ++i) {
        if (m.write_u16(us->buffer + i * 2, i < value.size() ? value[i] : 0).is_err()) {
            fault(m, true, us->buffer + i * 2);
            return;
        }
    }
    (void)m.write_u16(us_at, static_cast<u16>(value.size() * 2));
    m.set_return(kStatusSuccess);
}

// NTSTATUS LdrSetDllDirectory(PUNICODE_STRING DllDirectory). A NULL
// Buffer restores the standard order (current directory back); "" drops
// the current directory; the text is stored as given (relative,
// missing, trailing separator). Windows 11 returns 1 for every call.
void ntdll_LdrSetDllDirectory(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const GuestAddr us_at = m.arg_ptr(0);
    const auto us = read_counted(m, us_at);
    if (!us) {
        fault(m, false, us_at);
        return;
    }
    std::optional<std::string> value;
    if (us->buffer != 0) {
        GuestAddr fault_at = 0;
        const auto units = read_units(m, us->buffer, us->length / 2u, fault_at);
        if (!units) {
            fault(m, false, fault_at);
            return;
        }
        value = utf16_to_utf8(units->data(), static_cast<int>(units->size()));
    }
    if (ModuleManager* mm = mgr.module_manager()) mm->set_dll_directory(std::move(value));
    m.set_return(1);
}

// NTSTATUS LdrAddDllDirectory(PUNICODE_STRING Directory,
//                             PDLL_DIRECTORY_COOKIE Cookie).
// Drive-absolute or UNC/device paths only (else STATUS_INVALID_
// PARAMETER); the path must exist, as a directory or a file (else
// STATUS_OBJECT_NAME_NOT_FOUND); each call adds a new entry.
void ntdll_LdrAddDllDirectory(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const GuestAddr us_at = m.arg_ptr(0);
    const GuestAddr cookie_out = m.arg_ptr(1);
    const auto us = read_counted(m, us_at);
    if (!us) {
        fault(m, false, us_at);
        return;
    }
    GuestAddr fault_at = 0;
    const auto units = read_units(m, us->buffer, us->length / 2u, fault_at);
    if (!units) {
        fault(m, false, fault_at);
        return;
    }
    const std::string path = utf16_to_utf8(units->data(), static_cast<int>(units->size()));
    if (!absolute_directory_name(path)) {
        m.set_return(kStatusInvalidParameter);
        return;
    }
    std::string_view probe = path;
    if (probe.rfind("\\\\?\\", 0) == 0) probe.remove_prefix(4);
    if (mgr.vfs() != nullptr && !file_exists(mgr.vfs(), probe)) {
        m.set_return(kStatusObjectNameNotFound);
        return;
    }
    if (m.read_ptr(cookie_out).is_err()) {  // fault 12
        fault(m, true, cookie_out);
        return;
    }
    ModuleManager* mm = mgr.module_manager();
    const u64 cookie = mm != nullptr ? mm->add_dll_directory(path) : 0;
    if (cookie == 0) {
        m.set_return(kStatusNoMemory);
        return;
    }
    (void)m.write_ptr(cookie_out, cookie);
    m.set_return(kStatusSuccess);
}

// NTSTATUS LdrRemoveDllDirectory(DLL_DIRECTORY_COOKIE Cookie). Windows'
// cookie is the entry itself: NULL or garbage faults reading it (fault
// 13 / 55). A cookie this loader never issued faults the same way.
void ntdll_LdrRemoveDllDirectory(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const GuestAddr cookie = m.arg_ptr(0);
    ModuleManager* mm = mgr.module_manager();
    if (mm == nullptr || cookie == 0 || !mm->remove_dll_directory(cookie)) {
        fault(m, false, cookie);
        return;
    }
    m.set_return(kStatusSuccess);
}

// NTSTATUS LdrSetDefaultDllDirectories(ULONG DirectoryFlags): a nonzero
// combination of APPLICATION_DIR, USER_DIRS, SYSTEM32, DEFAULT_DIRS and
// SAFE_CURRENT_DIRS; DLL_LOAD_DIR, ALTERED_SEARCH_PATH or any other bit
// is STATUS_INVALID_PARAMETER (SetDefault flags=*).
void ntdll_LdrSetDefaultDllDirectories(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const u32 flags = static_cast<u32>(m.arg(0));
    constexpr u32 kAllowed =
        kSearchApplicationDir | kSearchUserDirs | kSearchSystem32 | kSearchDefaultDirs | kSafeCurrentDirs;
    if (flags == 0 || (flags & ~kAllowed) != 0) {
        m.set_return(kStatusInvalidParameter);
        return;
    }
    if (ModuleManager* mm = mgr.module_manager()) mm->set_default_dll_directories(flags);
    m.set_return(kStatusSuccess);
}

// NTSTATUS LdrGetDllPath(PCWSTR DllName, ULONG Flags, PWSTR* DllPath,
//                        PWSTR* SearchPaths). *SearchPaths is always
// NULL; *DllPath is freed with RtlReleasePath. Both outputs are written
// only on success, and NULL output pointers fault (fault 14 / 15).
void ntdll_LdrGetDllPath(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    const GuestAddr name_at = m.arg_ptr(0);
    const u32 flags = static_cast<u32>(m.arg(1));
    const GuestAddr path_out = m.arg_ptr(2);
    const GuestAddr search_out = m.arg_ptr(3);
    std::string name;
    if (name_at != 0) {
        GuestAddr fault_at = 0;
        const auto read = read_wide_z(m, name_at, fault_at);
        if (!read) {
            fault(m, false, fault_at);
            return;
        }
        name = *read;
    }
    ModuleManager* mm = mgr.module_manager();
    if (mm == nullptr) {
        unimplemented_once("LdrGetDllPath", "no module manager");
        m.set_return(kStatusNotImplemented);
        return;
    }
    const SearchPathResult path = compose_search_path(*mm, name, flags);
    if (path.status != kStatusSuccess) {
        m.set_return(path.status);
        return;
    }
    if (m.read_ptr(path_out).is_err()) {
        fault(m, true, path_out);
        return;
    }
    if (m.read_ptr(search_out).is_err()) {
        fault(m, true, search_out);
        return;
    }
    const GuestAddr text = allocate_path(m.memory(), utf8_to_utf16(join_search_path(path)));
    if (text == 0) {
        m.set_return(kStatusNoMemory);
        return;
    }
    (void)m.write_ptr(path_out, text);
    (void)m.write_ptr(search_out, 0);
    m.set_return(kStatusSuccess);
}

// VOID RtlReleasePath(PWSTR Path): frees a path LdrGetDllPath returned.
void ntdll_RtlReleasePath(Marshaler& m) {
    release_path(m.memory(), m.arg_ptr(0));
    m.set_return(0);
}

// NTSTATUS LdrGetProcedureAddressEx(PVOID DllHandle, PANSI_STRING Name,
//     ULONG Ordinal, PVOID* Address, ULONG Flags): every flag value is
// accepted and changes nothing measurable (GPAEx flags=*).
void ntdll_LdrGetProcedureAddressEx(Marshaler& m, NtdllExtManager& mgr) {
    (void)m.arg(4);
    ntdll::ldr_get_procedure_address(m, mgr);
}

// NTSTATUS LdrGetProcedureAddressForCaller(PVOID DllHandle,
//     PANSI_STRING Name, ULONG Ordinal, PVOID* Address, ULONG Flags,
//     PVOID* CallerAddress): the caller slot may be NULL or anything
// (GPAFC nullcb / fake_caller, fault 21 / 43).
void ntdll_LdrGetProcedureAddressForCaller(Marshaler& m, NtdllExtManager& mgr) {
    (void)m.arg(4);
    (void)m.arg_ptr(5);
    ntdll::ldr_get_procedure_address(m, mgr);
}

// NTSTATUS LdrQueryProcessModuleInformation(PRTL_PROCESS_MODULES Buffer,
//     ULONG Size, PULONG ReturnedSize): ReturnedSize (optional) always
// gets the full size; a short buffer is STATUS_INFO_LENGTH_MISMATCH
// with the records that fit written.
void ntdll_LdrQueryProcessModuleInformation(Marshaler& m, NtdllExtManager& mgr) {
    LastErrorGuard last_error;
    query_process_module_information(m, mgr);
}

constexpr ExportRow<NtdllExtManager> kLdrModuleExports[] = {
    row<NtdllExtManager, ntdll_LdrGetDllHandle>("LdrGetDllHandle", 0, 16),
    row<NtdllExtManager, ntdll_LdrGetDllHandleEx>("LdrGetDllHandleEx", 0, 20),
    row<NtdllExtManager, ntdll_LdrGetDllHandleByMapping>("LdrGetDllHandleByMapping", 0, 8),
    row<NtdllExtManager, ntdll_LdrGetDllHandleByName>("LdrGetDllHandleByName", 0, 12),
    row<NtdllExtManager, ntdll_LdrGetDllFullName>("LdrGetDllFullName", 0, 8),
    row<NtdllExtManager, ntdll_LdrAddRefDll>("LdrAddRefDll", 0, 8),
    row<NtdllExtManager, ntdll_LdrUnloadDll>("LdrUnloadDll", 0, 4),
    row<NtdllExtManager, ntdll_LdrFindEntryForAddress>("LdrFindEntryForAddress", 0, 8),
    row<NtdllExtManager, ntdll_LdrEnumerateLoadedModules>("LdrEnumerateLoadedModules", 0, 12),
    row<NtdllExtManager, ntdll_LdrDisableThreadCalloutsForDll>("LdrDisableThreadCalloutsForDll", 0, 4),
    row<NtdllExtManager, ntdll_LdrGetDllDirectory>("LdrGetDllDirectory", 0, 4),
    row<NtdllExtManager, ntdll_LdrSetDllDirectory>("LdrSetDllDirectory", 0, 4),
    row<NtdllExtManager, ntdll_LdrAddDllDirectory>("LdrAddDllDirectory", 0, 8),
    row<NtdllExtManager, ntdll_LdrRemoveDllDirectory>("LdrRemoveDllDirectory", 0, 4),
    row<NtdllExtManager, ntdll_LdrSetDefaultDllDirectories>("LdrSetDefaultDllDirectories", 0, 4),
    row<NtdllExtManager, ntdll_LdrGetDllPath>("LdrGetDllPath", 0, 16),
    row<NtdllExtManager, ntdll_RtlReleasePath>("RtlReleasePath", 0, 4),
    row<NtdllExtManager, ntdll_LdrGetProcedureAddressEx>("LdrGetProcedureAddressEx", 0, 20),
    row<NtdllExtManager, ntdll_LdrGetProcedureAddressForCaller>("LdrGetProcedureAddressForCaller", 0, 24),
    row<NtdllExtManager, ntdll_LdrQueryProcessModuleInformation>("LdrQueryProcessModuleInformation", 0, 12),
};

}  // namespace

void append_ldr_module_exports(NtdllExtManager& mgr, DllExports& exports) {
    append_rows(exports, kLdrModuleExports, mgr);
}

}  // namespace vitreo::winapi::ntdll
