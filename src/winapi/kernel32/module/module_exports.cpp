// SPDX-License-Identifier: LGPL-2.1-only

/// @file module_exports.cpp
/// @brief kernel32 GetModuleHandle / GetProcAddress / LoadLibrary / FreeLibrary /
/// GetModuleFileName and API-set query exports

#include "winapi/kernel32/module/module_exports.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/loader/module_internal.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "ipc/ipc_gate.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "core/pe/imports/api_set_resolver.hpp"
#include "core/pe/imports/api_set_availability.hpp"
#include "core/pe/imports/api_set_query_export.inc"
#include "capsule/vfs/filesystem.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/ntdll_switches.hpp"
#include "core/base/diag_switches.hpp"

#include <vitreo/result.hpp>
#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdlib>
#include <unistd.h>
#include <cstring>
#include <filesystem>
#include <cstdio>
#include <string>
#include <vector>
#include <functional>
#include <unordered_set>
#include <vitreo/diagnostics.hpp>

namespace vitreo::winapi::inline kernel32 {

namespace {

/// A failed dynamic export lookup is a loader event, not an IPC one.
///
/// These misses used to be logged through `ipc::ipc_log`, i.e. gated on
/// VITREO_IPC_TRACE. Nobody enabling an *IPC* trace is looking for a missing
/// export, so a real defect stayed invisible: Mono's P/Invoke fallback calls
/// GetProcAddress on every loaded module, and the miss that mattered was never
/// printed. Give it its own gate so it can be asked for by name.
///
/// Not unconditional on purpose: probing for an optional export and handling
/// NULL is normal, documented Windows practice, so a miss is suspicious rather
/// than always wrong.
/// VITREO_EXPORT_TRACE=1 logs misses; =2 also logs every successful
/// GetProcAddress (module, name, result), to see what a guest resolves.
int export_trace_level() {
    static const int level = [] {
        const char* v = switches::ntdll::export_trace.c_str();
        if (v == nullptr || (v[0] == '0' && v[1] == '\0')) return 0;
        return v[0] == '2' ? 2 : 1;
    }();
    return level;
}

__attribute__((format(printf, 1, 2)))
void export_miss_log(const char* fmt, ...) {
    if (export_trace_level() == 0) return;
    char line[1024];
    const int prefix = std::snprintf(line, sizeof(line), "[export pid=%d] ",
                                     static_cast<int>(::getpid()));
    if (prefix < 0) return;
    std::va_list ap;
    va_start(ap, fmt);
    const int body = std::vsnprintf(
        line + prefix, sizeof(line) - static_cast<std::size_t>(prefix) - 1,
        fmt, ap);
    va_end(ap);
    if (body < 0) return;
    std::size_t len = static_cast<std::size_t>(prefix) +
                      static_cast<std::size_t>(body);
    if (len >= sizeof(line) - 1) len = sizeof(line) - 2;
    line[len] = '\n';
    (void)::write(2, line, len + 1);
}

}  // namespace

// =============================================================================
// Win32 Thunk Implementations
// =============================================================================

void impl_GetModuleHandleA(Marshaler& m, ModuleManager& mm) {
    // HMODULE GetModuleHandleA(LPCSTR lpModuleName)
    GuestAddr name_ptr = m.arg_ptr(0);

    GuestAddr result = 0;
    std::string name = "(null)";
    if (name_ptr == 0) {
        result = mm.get_module_handle("");
    } else {
        auto str_result = m.read_ansi_string(name_ptr);
        if (str_result.is_ok()) {
            name = str_result.value();
            result = mm.get_module_handle(name);
        }
    }
    VITREO_TRACE( "[module] GetModuleHandleA(\"%s\") → 0x%llx\n",
                 name.c_str(), static_cast<unsigned long long>(result));
    // A module that is not loaded reports ERROR_MOD_NOT_FOUND. Guests probe
    // for optional DLLs with GetModuleHandle and read the error to tell
    // "not loaded" apart from a call that simply returned a null handle.
    if (result == 0) {
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
    }
    m.set_return(result);
}

void impl_GetModuleHandleW(Marshaler& m, ModuleManager& mm) {
    // HMODULE GetModuleHandleW(LPCWSTR lpModuleName)
    GuestAddr name_ptr = m.arg_ptr(0);

    GuestAddr result = 0;
    std::string name = "(null)";
    if (name_ptr == 0) {
        result = mm.get_module_handle("");
    } else {
        auto str_result = m.read_wide_string(name_ptr);
        if (str_result.is_ok()) {
            name = str_result.value();
            result = mm.get_module_handle(name);
        }
    }
    VITREO_TRACE("[module] GetModuleHandleW(\"%s\") -> 0x%llx\n",
                 name.c_str(), static_cast<unsigned long long>(result));
    // A module that is not loaded reports ERROR_MOD_NOT_FOUND. Guests probe
    // for optional DLLs with GetModuleHandle and read the error to tell
    // "not loaded" apart from a call that simply returned a null handle.
    if (result == 0) {
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
    }
    m.set_return(result);
}

void impl_GetProcAddress(Marshaler& m, ModuleManager& mm) {
    // FARPROC GetProcAddress(HMODULE hModule, LPCSTR lpProcName)
    GuestAddr hmod = m.arg_ptr(0);
    GuestAddr name_ptr = m.arg_ptr(1);

    // Learn LoadLibraryEx AS_DATAFILE: GetProcAddress is not valid on a
    // data-file handle (loader_contract_probe.expected → ERROR_MOD_NOT_FOUND).
    if (mm.is_data_file_handle(hmod) || (hmod & 3u) != 0) {
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
        m.set_return(0u);
        return;
    }

    GuestAddr result = 0;
    // Real Windows behaviour: GetProcAddress returns NULL when the export
    // is not present and sets ERROR_PROC_NOT_FOUND.  Auto-stubbing missing
    // exports here would break the very common feature-detection pattern
    //
    //     pfn = GetProcAddress(h, "MaybeNewerApi");
    //     if (pfn) pfn(...);
    //
    // because `pfn` would be a non-NULL stub that returns 0xFFFFFFFF, and
    // the caller would then dereference that bogus value.  Static-import
    // resolution (PE loader IAT patching) keeps its own auto-stub path so
    // images with unsatisfiable static imports still load.
    // Learn: an ordinal is in the low word "and the high-order word must be
    // zero" -- for a 64-bit LPCSTR that is every bit above 15 (IS_INTRESOURCE).
    // Testing only bits 16-31 misread a name above 4 GiB as an ordinal.
    if (name_ptr != 0 && (static_cast<u64>(name_ptr) >> 16) == 0) {
        result = mm.get_proc_address_by_ordinal(hmod, static_cast<u16>(name_ptr));
        const std::string* mod_nm = mm.name_for_base(hmod);
        VITREO_TRACE( "[module] GetProcAddress(0x%llx=%s, ord=%u) → 0x%llx\n",
                     static_cast<unsigned long long>(hmod),
                     mod_nm ? mod_nm->c_str() : "?",
                     static_cast<unsigned>(name_ptr),
                     static_cast<unsigned long long>(result));
    } else if (name_ptr != 0) {
        auto str_result = m.read_ansi_string(name_ptr);
        if (str_result.is_ok()) {
            result = mm.get_proc_address(hmod, str_result.value());
            const std::string* traced_module = mm.name_for_base(hmod);
            VITREO_TRACE( "[module] GetProcAddress(0x%llx=%s, \"%s\") → 0x%llx\n",
                         static_cast<unsigned long long>(hmod),
                         traced_module ? traced_module->c_str() : "?",
                         str_result.value().c_str(),
                         static_cast<unsigned long long>(result));
            if (result == 0) {
                // No thunk by that name -- it may be a DATA export. Those are
                // variables (_HUGE, _environ, _wcmdln, _adjust_fdiv ...), so
                // they are bound straight into the import table at load time
                // and have no thunk to find; a guest resolving one through
                // GetProcAddress still expects its address, which is what
                // Windows returns.
                if (const std::string* mod_nm = mm.name_for_base(hmod)) {
                    result = mm.registry().lookup_data_export(
                        *mod_nm, str_result.value());
                }
                if (result == 0) {
                    result = static_cast<GuestAddr>(
                        mm.resolve_crt_data(str_result.value()));
                }
            }
            if (result == 0) {
                // A null return here is the seed of a later null indirect call
                // if the guest skips its own null-check. Log misses so missing
                // Windows exports the guest dynamically resolves are visible.
                // Rate-limit: RCT3 hammered DebugSetMute misses thousands of
                // times per menu frame and the IPC log I/O starved the UI.
                static thread_local std::string s_last_miss;
                static thread_local u32 s_miss_repeat = 0;
                const std::string& miss_name = str_result.value();
                if (miss_name == s_last_miss) {
                    ++s_miss_repeat;
                    if (s_miss_repeat > 4u && (s_miss_repeat & 0xFFu) != 0u) {
                        // skip
                    } else {
                        u64 caller = 0;
                        if (m.has_cpu()) {
                            auto* cpu = m.cpu();
                            if (cpu->is_64bit()) {
                                auto read = m.memory().read_u64(
                                    static_cast<GuestAddr>(cpu->gpr.rsp));
                                if (read.is_ok()) caller = read.value();
                            } else {
                                auto read = m.memory().read_u32(
                                    static_cast<GuestAddr>(cpu->sp()));
                                if (read.is_ok()) caller = read.value();
                            }
                        }
                        export_miss_log(
                            "GetProcAddress MISS hmod=0x%llx \"%s\" "
                            "caller=0x%llx (repeat=%u)",
                            static_cast<unsigned long long>(hmod),
                            miss_name.c_str(),
                            static_cast<unsigned long long>(caller),
                            s_miss_repeat);
                    }
                } else {
                    s_last_miss = miss_name;
                    s_miss_repeat = 1;
                    u64 caller = 0;
                    if (m.has_cpu()) {
                        auto* cpu = m.cpu();
                        if (cpu->is_64bit()) {
                            auto read = m.memory().read_u64(
                                static_cast<GuestAddr>(cpu->gpr.rsp));
                            if (read.is_ok()) caller = read.value();
                        } else {
                            auto read = m.memory().read_u32(
                                static_cast<GuestAddr>(cpu->sp()));
                            if (read.is_ok()) caller = read.value();
                        }
                    }
                    export_miss_log(
                        "GetProcAddress MISS hmod=0x%llx \"%s\" caller=0x%llx",
                        static_cast<unsigned long long>(hmod),
                        miss_name.c_str(),
                        static_cast<unsigned long long>(caller));
                }
            }
        }
    }
    if (result == 0) {
        set_last_error(error_codes::ERROR_PROC_NOT_FOUND);
    } else if (export_trace_level() >= 2) {
        const std::string* mod_nm = mm.name_for_base(hmod);
        u64 caller = 0;
        if (m.has_cpu()) {
            auto* cpu = m.cpu();
            caller = cpu->is_64bit()
                ? m.memory().read_u64(static_cast<GuestAddr>(cpu->gpr.rsp)).value_or(0)
                : m.memory().read_u32(static_cast<GuestAddr>(cpu->sp())).value_or(0);
        }
        if (name_ptr != 0 && (name_ptr >> 16) != 0) {
            auto name = m.read_ansi_string(name_ptr);
            export_miss_log("GetProcAddress HIT %s!\"%s\" -> 0x%llx caller=0x%llx",
                            mod_nm ? mod_nm->c_str() : "?",
                            name.is_ok() ? name.value().c_str() : "?",
                            static_cast<unsigned long long>(result),
                            static_cast<unsigned long long>(caller));
        } else {
            export_miss_log("GetProcAddress HIT %s!#%llu -> 0x%llx caller=0x%llx",
                            mod_nm ? mod_nm->c_str() : "?",
                            static_cast<unsigned long long>(name_ptr),
                            static_cast<unsigned long long>(result),
                            static_cast<unsigned long long>(caller));
        }
    }
    m.set_return(result);
}

// VITREO_LOG_LOADLIB=1: report the guest return address of a dynamic load.
// The module-relative caller identifies the routine that decides *which*
// module to load, which is what a "why was this never loaded" investigation
// needs -- the request name alone cannot point at the deciding code.
static void log_loadlib_caller(Marshaler& m, const std::string& what) {
    static const bool on = switches::diag::log_loadlib.enabled();
    if (!on || !m.has_cpu()) return;
    const GuestAddr sp = static_cast<GuestAddr>(m.cpu()->sp());
    u64 caller = 0;
    if (m.cpu_is_64bit()) {
        auto r = m.read_u64(sp);
        if (r.is_ok()) caller = r.value();
    } else {
        auto r = m.read_u32(sp);
        if (r.is_ok()) caller = r.value();
    }
    fprintf(stderr, "[module] LoadLibrary caller ret=0x%llx for \"%s\"\n",
            static_cast<unsigned long long>(caller), what.c_str());
}

void impl_LoadLibraryA(Marshaler& m, ModuleManager& mm) {
    // HMODULE LoadLibraryA(LPCSTR lpLibFileName)
    GuestAddr name_ptr = m.arg_ptr(0);

    GuestAddr result = 0;
    if (name_ptr != 0) {
        auto str_result = m.read_ansi_string(name_ptr);
        if (str_result.is_ok()) {
            log_loadlib_caller(m, str_result.value());
            result = mm.load_library(str_result.value());
        }
    } else {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
    }
    m.set_return(result);
}

void impl_LoadLibraryW(Marshaler& m, ModuleManager& mm) {
    // HMODULE LoadLibraryW(LPCWSTR lpLibFileName)
    GuestAddr name_ptr = m.arg_ptr(0);

    GuestAddr result = 0;
    if (name_ptr != 0) {
        auto str_result = m.read_wide_string(name_ptr);
        if (str_result.is_ok()) {
            if (str_result.value().empty()) {
                // loader_contract_probe.expected LoadLibraryW("") → null err=57
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            } else {
                log_loadlib_caller(m, str_result.value());
                result = mm.load_library(str_result.value());
            }
        }
    } else {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
    }
    m.set_return(result);
}

void impl_FreeLibrary(Marshaler& m, ModuleManager& mm) {
    // BOOL FreeLibrary(HMODULE hLibModule)
    GuestAddr hmod = m.arg_ptr(0);

    if (module_diag_enabled()) {
        // Which code dropped the reference: an unload that runs a DLL's
        // DLL_PROCESS_DETACH while its own threads still run is otherwise
        // anonymous in the trace.
        const GuestAddr caller = static_cast<GuestAddr>(m.guest_return_address());
        const auto at = mm.module_for_address(caller);
        fprintf(stderr, "[module] FreeLibrary(0x%llx) called from 0x%llx (%s+0x%x)\n",
                static_cast<unsigned long long>(hmod), static_cast<unsigned long long>(caller),
                at.info != nullptr ? at.info->name.c_str() : "?", at.rva);
    }
    bool ok = mm.free_library(hmod);
    m.set_return(ok ? 1u : 0u);
}

void impl_DisableThreadLibraryCalls(Marshaler& m, ModuleManager& mm) {
    const GuestAddr module = m.arg_ptr(0);
    const bool ok = mm.disable_thread_library_calls(module);
    VITREO_TRACE("[module] DisableThreadLibraryCalls(0x%llx) -> %s\n",
                 static_cast<unsigned long long>(module), ok ? "TRUE" : "FALSE");
    m.set_return(ok ? 1u : 0u);
}

namespace {

/// GetModuleFileNameA/W buffer contract (Learn, Vista+ behaviour; measured by
/// tools/oracle_probe/module_filename_probe.c / .expected), in TCHARs:
///  - the name fits (length < nSize): name + NUL, returns the length, last
///    error ERROR_SUCCESS;
///  - otherwise: the first nSize-1 TCHARs + NUL, returns nSize,
///    ERROR_INSUFFICIENT_BUFFER; nSize == 0 writes nothing and returns 0.
template <typename Unit, typename WriteUnit>
u32 store_module_file_name(const std::vector<Unit>& name, u32 capacity,
                           GuestAddr buffer, WriteUnit write_unit) {
    const u32 length = static_cast<u32>(name.size());
    if (capacity == 0) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    const bool fits = length < capacity;
    const u32 copied = fits ? length : capacity - 1;
    if (buffer != 0) {
        for (u32 i = 0; i < copied; ++i) write_unit(buffer, i, name[i]);
        write_unit(buffer, copied, Unit{0});
    }
    set_last_error(fits ? error_codes::ERROR_SUCCESS
                        : error_codes::ERROR_INSUFFICIENT_BUFFER);
    return fits ? length : capacity;
}

} // namespace

void impl_GetModuleFileNameA(Marshaler& m, ModuleManager& mm) {
    // DWORD GetModuleFileNameA(HMODULE hModule, LPSTR lpFilename, DWORD nSize)
    // Learn: *A writes ANSI (CP_ACP) TCHARs, not host UTF-8 bytes.
    const std::string* path = mm.module_path(m.arg_ptr(0));
    if (path == nullptr) {
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
        m.set_return(0);
        return;
    }
    const std::string acp = utf8_to_acp(*path);
    const std::vector<u8> name(acp.begin(), acp.end());
    m.set_return(store_module_file_name(
        name, static_cast<u32>(m.arg(2)), m.arg_ptr(1),
        [&m](GuestAddr base, u32 i, u8 unit) { (void)m.write_u8(base + i, unit); }));
}

void impl_GetModuleFileNameW(Marshaler& m, ModuleManager& mm) {
    // DWORD GetModuleFileNameW(HMODULE hModule, LPWSTR lpFilename, DWORD nSize)
    const std::string* path = mm.module_path(m.arg_ptr(0));
    if (path == nullptr) {
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
        m.set_return(0);
        return;
    }
    // Length and truncation are in UTF-16 units, not UTF-8 bytes.
    constexpr u32 kCpUtf8 = 65001;
    const auto* bytes = reinterpret_cast<const u8*>(path->data());
    std::vector<u16> name(codepage::multi_byte_to_wide(
                              kCpUtf8, 0, bytes, path->size(), nullptr, 0).count);
    if (!name.empty()) {
        (void)codepage::multi_byte_to_wide(kCpUtf8, 0, bytes, path->size(),
                                           name.data(), name.size());
    }
    m.set_return(store_module_file_name(
        name, static_cast<u32>(m.arg(2)), m.arg_ptr(1),
        [&m](GuestAddr base, u32 i, u16 unit) { (void)m.write_u16(base + i * 2u, unit); }));
}

// =============================================================================
// Export Table Factory
// =============================================================================

namespace {

void kernel32_IsApiSetImplemented(Marshaler& m) {
        const auto contract = m.read_ansi_string(m.arg_ptr(0));
        if (contract.is_err()) { m.set_return(0); return; }
        if constexpr (pe::certified_api_sets.empty()) {
            static std::once_flag unavailable;
            std::call_once(unavailable, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!IsApiSetImplemented: complete API-set availability certification is pending\n");
            });
        }
        // Neither success nor absence changes the caller's LastError.
        m.set_return(pe::is_api_set_implemented(contract.value()) ? 1u : 0u);
}

void kernel32_ApiSetQueryApiSetPresence(Marshaler& m, ModuleManager& mm) {
        // Learn declares BOOL, but both real Windows bitnesses return raw
        // STATUS_SUCCESS (zero) and write a single BOOLEAN. Undocumented
        // validation/fault rules: apiset_presence_probe{32,64}.expected.
        const GuestAddr descriptor = m.arg_ptr(0);
        const GuestAddr present = m.arg_ptr(1);
        const auto length = m.read_u16(descriptor);
        if (length.is_err()) { m.raise_access_violation(false, descriptor); return; }
        const usize units = length.value() / sizeof(u16);
        std::string contract;
        bool ascii = true;
        // Windows short names (<=4 WCHARs) do not dereference Buffer.
        if (units > 4) {
            // SDK Winternl.h UNICODE_STRING: USHORT Length, MaximumLength,
            // pointer-aligned PWSTR Buffer. MaximumLength is not consulted.
            struct Descriptor32 { u16 length, maximum; u32 buffer; };
            struct Descriptor64 { u16 length, maximum; alignas(u64) u64 buffer; };
            const usize offset = m.cpu_is_64bit() ? offsetof(Descriptor64, buffer)
                                                 : offsetof(Descriptor32, buffer);
            const auto buffer = m.read_ptr(descriptor + offset);
            if (buffer.is_err()) { m.raise_access_violation(false, descriptor + offset); return; }
            contract.reserve(units);
            for (usize i = 0; i < units; ++i) {
                const GuestAddr address = buffer.value() + i * sizeof(u16);
                const auto ch = m.read_u16(address);
                if (ch.is_err()) { m.raise_access_violation(false, address); return; }
                if (ch.value() > 0x7f) ascii = false;
                contract.push_back(static_cast<char>(ch.value() & 0x7f));
            }
        }
        const auto host = ascii ? pe::api_set_namespace_host(contract) : std::string_view{};
        const u8 value = !host.empty() && mm.registry().has_dll(host) ? 1u : 0u;
        if (m.write_u8(present, value).is_err()) {
            m.raise_access_violation(true, present); return;
        }
        // No success, absence, or fault path changes LastError.
        m.set_return(0);
}

void kernel32_LoadLibraryA(Marshaler& m, ModuleManager& mm) {
            const GuestAddr name = m.arg_ptr(0);
            impl_LoadLibraryA(m, mm);
            VITREO_TRACE("[module] LoadLibraryA(\"%s\") -> 0x%llx\n",
                         name ? m.read_ansi_string(name).value_or("?").c_str() : "(null)",
                         static_cast<unsigned long long>(m.return_value()));
}

void kernel32_LoadLibraryW(Marshaler& m, ModuleManager& mm) {
            const GuestAddr name = m.arg_ptr(0);
            impl_LoadLibraryW(m, mm);
            VITREO_TRACE("[module] LoadLibraryW(\"%s\") -> 0x%llx\n",
                         name ? m.read_wide_string(name).value_or("?").c_str() : "(null)",
                         static_cast<unsigned long long>(m.return_value()));
}

constexpr ExportRow<ModuleManager> kApiSetExports[] = {
    row<ModuleManager, kernel32_IsApiSetImplemented>("IsApiSetImplemented", 0, 4),
    row<ModuleManager, kernel32_ApiSetQueryApiSetPresence>(VITREO_API_SET_PRESENCE_EXPORT, 0, 8),
};

constexpr ExportRow<ModuleManager> kModuleExports[] = {
    // GetModuleHandleA (1 arg, stdcall_bytes=4)
    row<ModuleManager, impl_GetModuleHandleA>("GetModuleHandleA", 1, 4),
    // GetModuleHandleW (1 arg, stdcall_bytes=4)
    row<ModuleManager, impl_GetModuleHandleW>("GetModuleHandleW", 2, 4),
    // GetProcAddress (2 args, stdcall_bytes=8)
    row<ModuleManager, impl_GetProcAddress>("GetProcAddress", 3, 8),
    // LoadLibraryA (1 arg, stdcall_bytes=4)
    row<ModuleManager, kernel32_LoadLibraryA>("LoadLibraryA", 4, 4),
    // LoadLibraryW (1 arg, stdcall_bytes=4)
    row<ModuleManager, kernel32_LoadLibraryW>("LoadLibraryW", 5, 4),
    // FreeLibrary (1 arg, stdcall_bytes=4)
    row<ModuleManager, impl_FreeLibrary>("FreeLibrary", 6, 4),
    // GetModuleFileNameA (3 args, stdcall_bytes=12)
    row<ModuleManager, impl_GetModuleFileNameA>("GetModuleFileNameA", 7, 12),
    // GetModuleFileNameW (3 args, stdcall_bytes=12)
    row<ModuleManager, impl_GetModuleFileNameW>("GetModuleFileNameW", 8, 12),
    row<ModuleManager, impl_DisableThreadLibraryCalls>("DisableThreadLibraryCalls", 9, 4),
};

}  // namespace

DllExports make_module_exports(ModuleManager& mm) {
    DllExports exports;
    append_rows(exports, kApiSetExports, mm);

    exports.entries.reserve(11);

    append_rows(exports, kModuleExports, mm);

    return exports;
}

} // namespace vitreo::winapi::kernel32
