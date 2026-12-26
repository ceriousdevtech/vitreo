/// @file get_proc_address.cpp
/// @brief ModuleManager::get_proc_address (GetProcAddress) and forwarder resolution.
///
/// Resolves an export of a loaded module, following forwarded exports
/// (resolve_forwarded_export).

#include "module.hpp"
#include "module_internal.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/msvcrt/memory/vcruntime_interpose.hpp"
#include "ipc/ipc_gate.hpp"

#include "core/pe/parser/pe_parser.hpp"
#include "core/pe/imports/api_set_resolver.hpp"
#include "capsule/vfs/filesystem.hpp"
#include <vitreo/result.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <unistd.h>
#include <cstring>
#include <filesystem>
#include <cstdio>
#include <string>
#include <vector>
#include <functional>
#include <mutex>
#include <unordered_set>

#include <vitreo/diagnostics.hpp>

namespace vitreo::winapi::inline ntdll {

// A successful lookup leaves the thread's last error untouched (measured on
// Windows 11: tools/oracle_probe/last_error_on_success_probe.expected).
GuestAddr ModuleManager::get_proc_address(GuestAddr module_base,
                                           std::string_view func_name) const {
    // Table lookups under the shared table lock; everything that can take the
    // loader lock (a forwarder resolution loads its target) runs after it is
    // released, on copies.
    std::string dll_key;
    bool image_backed = false;
    bool is_synthetic = false;
    std::string forwarder;
    GuestAddr hit = 0;
    vcrt::LookupModule interpose_mod{};
    {
        std::shared_lock<HostRwLock> tables(m_tables_mutex);
        const std::string* dll_name = name_for_base(module_base);
        if (!dll_name) {
            set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
            return 0;
        }
        dll_key = *dll_name;

        auto it = modules_by_name_.find(dll_key);
        if (it != modules_by_name_.end() &&
            (it->second.is_pe_backed() || it->second.synthetic_image)) {
            image_backed = true;
            is_synthetic = it->second.synthetic_image;
            auto ex = it->second.exports_by_name.find(std::string(func_name));
            if (ex != it->second.exports_by_name.end()) {
                // A real PE image may be the redistributable runtime the
                // vcruntime140 interposer serves; decide that after the
                // table lock is released (it reads guest memory and may
                // write a stub).
                if (m_memory == nullptr || !it->second.is_pe_backed()) {
                    return ex->second;
                }
                hit = ex->second;
                interpose_mod = {it->second.base_address, it->second.image_end,
                                 it->second.bitness};
            }

            auto fwd = it->second.forwarders_by_name.find(std::string(func_name));
            if (fwd != it->second.forwarders_by_name.end()) {
                forwarder = fwd->second;
            }
        }
    }

    if (hit != 0) {
        return vcrt::interpose_lookup(*m_memory, registry_, interpose_mod,
                                      func_name, hit);
    }

    if (image_backed) {
        if (!forwarder.empty()) {
            const GuestAddr target = resolve_forwarded_export(forwarder, 0, module_base);
            if (target != 0) {
                return target;
            }
        }

        // Compatibility fallback: some real Windows DLLs resolve missing
        // exports via API-set or companion thunk layers. If the mapped PE does
        // not have the symbol, try the thunk registry for this DLL name.
        std::string dll_with_ext = ModuleManager::thunk_registry_dll_key(dll_key);
        auto thunk = registry_.get_thunk_address(dll_with_ext, func_name);
        if (thunk.is_ok()) {
            return registry_.guest_entry(thunk.value());
        }
        // A data export (a variable, not a thunk) by its name.
        if (const GuestAddr data = registry_.lookup_data_export(dll_with_ext, func_name)) {
            return data;
        }
        // An in-box DLL listed as another's dependency, not implemented here
        // (load_system_dependencies): Windows has exports Vitreo does not.
        if (is_synthetic && !registry_.has_dll(dll_with_ext)) {
            static std::mutex mutex;
            static std::unordered_set<std::string> reported;
            std::lock_guard lock(mutex);
            if (reported.insert(dll_with_ext + "!" + std::string(func_name)).second) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED %s!%.*s: GetProcAddress -> ERROR_PROC_NOT_FOUND\n",
                             dll_with_ext.c_str(), static_cast<int>(func_name.size()), func_name.data());
            }
        }

        set_last_error(error_codes::ERROR_PROC_NOT_FOUND);
        return 0;
    }

    // ThunkRegistry stores DLLs under the full "name.dll" / "name.drv" key.
    std::string dll_with_ext = ModuleManager::thunk_registry_dll_key(dll_key);

    auto result = registry_.get_thunk_address(dll_with_ext, func_name);
    if (result.is_ok()) {
        return registry_.guest_entry(result.value());
    }
    if (const GuestAddr data = registry_.lookup_data_export(dll_with_ext, func_name)) {
        return data;
    }

    set_last_error(error_codes::ERROR_PROC_NOT_FOUND);
    return 0;
}


GuestAddr ModuleManager::resolve_forwarded_export(std::string_view forwarder,
                                                   unsigned depth,
                                                   GuestAddr source) const {
    // Forwarder chains are legal (A forwards to B, which forwards to C), but
    // a malformed image can make one cyclic. Windows caps the walk; so do we.
    constexpr unsigned kMaxForwarderDepth = 8;
    // A chained forwarder re-enters through get_proc_address, so the depth the
    // caller passes only starts the walk; the running count has to live across
    // that re-entry. It is per-thread because module lookups are.
    static thread_local unsigned active_depth = 0;
    if (depth + active_depth >= kMaxForwarderDepth) {
        return 0;
    }
    ++active_depth;
    struct DepthGuard {
        unsigned& d;
        ~DepthGuard() { --d; }
    } depth_guard{active_depth};

    // "TargetDll.ExportName" / "TargetDll.#123". The DLL name carries no
    // extension, and API-set names ("api-ms-win-core-heap-l1-1-0") contain no
    // dots, so the final '.' is the separator.
    const auto dot = forwarder.rfind('.');
    if (dot == std::string_view::npos || dot == 0 ||
        dot + 1 >= forwarder.size()) {
        return 0;
    }
    const std::string_view target_dll = forwarder.substr(0, dot);
    const std::string_view target_sym = forwarder.substr(dot + 1);

    std::optional<u16> ordinal;
    if (target_sym.front() == '#') {
        const auto digits = target_sym.substr(1);
        if (digits.empty()) return 0;
        u32 value = 0;
        for (char digit : digits) {
            if (digit < '0' || digit > '9') return 0;
            value = value * 10 + static_cast<u32>(digit - '0');
            if (value > 0xFFFFu) return 0;
        }
        ordinal = static_cast<u16>(value);
    }

    auto& self = const_cast<ModuleManager&>(*this);
    std::string dll_with_ext(target_dll);
    dll_with_ext += ".dll";
    if (const auto loaded =
            self.resolve_forwarder_to_loaded(dll_with_ext, ordinal, target_sym, source)) {
        return *loaded;
    }

    // Resolving a forwarder loads the target module, which is loader state.
    // GetProcAddress is a query from the guest's point of view but not from
    // the loader's; Windows has the same asymmetry (LdrpResolveProcedure-
    // AddressEx loads the forwarded-to module on demand).
    std::lock_guard<ntdll::LoaderLock> loader_guard(self.m_loader_mutex);

    GuestAddr target_base = get_module_handle(dll_with_ext);
    const bool transfer_reference = target_base == 0;
    if (target_base == 0) {
        target_base = self.load_library(dll_with_ext);
    }
    if (target_base == 0) {
        return 0;
    }

    const GuestAddr target = ordinal
        ? get_proc_address_by_ordinal(target_base, *ordinal)
        : get_proc_address(target_base, target_sym);
    if (target != 0) {
        self.retain_import_dependency(source, target_base, transfer_reference);
    } else if (transfer_reference) {
        const u32 last_error = get_last_error();
        (void)self.free_library(target_base);
        set_last_error(last_error);
    }
    return target;
}

std::optional<GuestAddr> ModuleManager::resolve_forwarder_to_loaded(
    const std::string& dll_with_ext, std::optional<u16> ordinal, std::string_view symbol,
    GuestAddr source) {
    const GuestAddr target_base = get_module_handle(dll_with_ext);
    if (target_base == 0 || !retain_loaded_dependency(source, target_base, false)) {
        return std::nullopt;
    }
    const GuestAddr target = ordinal ? get_proc_address_by_ordinal(target_base, *ordinal)
                                     : get_proc_address(target_base, symbol);
    if (target != 0 && !retain_loaded_dependency(source, target_base, true)) {
        return std::nullopt;
    }
    return target;
}

} // namespace vitreo::winapi::ntdll
