/// @file free_library.cpp
/// @brief ModuleManager::free_library (FreeLibrary) and module unload.
///
/// Drops a module reference and unloads what nothing references any more:
/// collect_unreferenced_modules, detach_module and unmap_module.

#include "module.hpp"
#include "module_internal.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/core/marshaler.hpp"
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
#include <unordered_set>

#include <vitreo/diagnostics.hpp>

namespace vitreo::winapi::inline ntdll {

namespace {

/// True when a guest thread other than the caller is still inside [base, end).
/// RIP is the strong signal. A thread blocked in a host call has its return
/// address on the stack, so a short stack walk covers that too. The image base
/// itself is ignored: it is the HMODULE and is often spilled by the caller.
bool thread_still_inside_image(GuestAddr base, GuestAddr end) {
    const u32 self = ThreadManager::get_current_thread_id_static();
    const auto samples = ThreadSuspendRegistry::instance().sample_threads();
    GuestMemory* memory = ThreadSuspendRegistry::instance().guest_memory();
    for (const auto& sample : samples) {
        if (sample.tid == self) continue;
        const auto inside = [&](u64 addr) {
            return addr > base && addr < end;
        };
        if (inside(sample.rip)) return true;
        if (memory == nullptr || sample.sp == 0) continue;
        const u64 sp = sample.is_64bit ? sample.sp : (sample.sp & 0xffffffffu);
        const int slots = sample.is_64bit ? 48 : 24;
        const u64 step = sample.is_64bit ? 8u : 4u;
        for (int i = 0; i < slots; ++i) {
            u64 value = 0;
            if (sample.is_64bit) {
                const auto word = memory->read_u64(
                    static_cast<GuestAddr>(sp + static_cast<u64>(i) * step));
                if (!word.is_ok()) break;
                value = word.value();
            } else {
                const auto word = memory->read_u32(
                    static_cast<GuestAddr>(sp + static_cast<u64>(i) * step));
                if (!word.is_ok()) break;
                value = word.value();
            }
            if (inside(value)) return true;
        }
    }
    return false;
}

}  // namespace

ModuleManager::ReleaseResult ModuleManager::release_module_reference_locked(
    GuestAddr module_base, bool loader_held) {
    const auto* name = name_for_base(module_base);
    if (!name) {
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
        return ReleaseResult::NotFound;
    }
    auto& info = modules_by_name_.at(*name);
    const bool detaching = detaching_locked(module_base);
    if (!loader_held && (detaching || info.state != ModuleInfo::State::Loaded)) {
        return ReleaseResult::NeedsLoaderLock;
    }
    if (info.pinned || module_base == main_module_base_ || detaching) {
        return ReleaseResult::Released;
    }

    const u32 import_count = import_reference_count_locked(module_base);
    if (module_diag_enabled()) {
        fprintf(stderr,
                "[module] FreeLibrary \"%s\" @ 0x%llx ref_count=%u imports=%u pe_backed=%d\n",
                info.name.c_str(),
                static_cast<unsigned long long>(module_base),
                info.ref_count.load(), import_count, info.is_pe_backed() ? 1 : 0);
    }
    if (info.ref_count == 0) {
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
        return ReleaseResult::NotFound;
    }
    // A borrowed HMODULE for an import-only image cannot consume an import.
    if (info.ref_count == import_count) return ReleaseResult::Released;
    if (!info.is_pe_backed() && info.ref_count == import_count + 1) {
        const auto* life = registry_.dll_lifecycle(info.name);
        if (life == nullptr || !life->unloads_on_last_free) return ReleaseResult::Released;
    }
    if (!loader_held && info.ref_count == import_count + 1) {
        return ReleaseResult::NeedsLoaderLock;
    }
    --info.ref_count;
    sync_loader_entry(info);
    return info.ref_count == import_count ? ReleaseResult::LastExplicit
                                          : ReleaseResult::Released;
}

bool ModuleManager::free_library(GuestAddr module_base) {
    std::optional<DataFileMapping> data_file;
    {
        std::unique_lock<HostRwLock> tables(m_tables_mutex);
        if (auto df = data_file_mappings_.find(module_base); df != data_file_mappings_.end()) {
            data_file = std::move(df->second);
            data_file_mappings_.erase(df);
        } else {
            switch (release_module_reference_locked(module_base, false)) {
            case ReleaseResult::Released: return true;
            case ReleaseResult::NotFound: return false;
            case ReleaseResult::LastExplicit:
            case ReleaseResult::NeedsLoaderLock: break;
            }
        }
    }
    // LoadLibraryEx AS_DATAFILE / AS_IMAGE_RESOURCE: FreeLibrary destroys the
    // mapping without touching any executable-module reference count (Learn)
    // and without the loader lock (loader_lock_probe). The handle left the
    // table first, so a racing FreeLibrary of it fails instead of unmapping
    // twice.
    if (data_file.has_value()) {
        if (m_pe_loader) {
            pe::LoadedImage img{};
            img.image_base = data_file->base;
            img.image_end = data_file->image_end;
            img.sections = std::move(data_file->sections);
            img.header_size = data_file->header_size;
            m_pe_loader->unload(img);
        }
        return true;
    }
    // Learn (FreeLibrary / DllMain): DLL_PROCESS_DETACH runs under the loader
    // lock, and an unload is a loader transaction like a load. Without it two
    // FreeLibrary calls, or FreeLibrary against a concurrent LoadLibrary, were
    // unserialized writers of the module tables.
    std::lock_guard<ntdll::LoaderLock> loader_guard(m_loader_mutex);

    ReleaseResult released;
    {
        std::unique_lock<HostRwLock> tables(m_tables_mutex);
        released = release_module_reference_locked(module_base, true);
    }
    if (released == ReleaseResult::NotFound) return false;
    if (released == ReleaseResult::LastExplicit) collect_unreferenced_modules(module_base);
    return true;
}

void ModuleManager::collect_unreferenced_modules(GuestAddr first) {
    const u32 last_error = get_last_error();
    std::unordered_set<GuestAddr> reachable;
    const auto visit_dependencies = [&](GuestAddr base, const auto& visit) -> void {
        if (!reachable.insert(base).second) return;
        const auto edges = m_import_dependencies.find(base);
        if (edges == m_import_dependencies.end()) return;
        for (GuestAddr dependency : edges->second) visit(dependency, visit);
    };
    const auto has_explicit_reference = [&](const ModuleInfo& info, u32 temporary_refs) {
        return info.ref_count > import_reference_count_locked(info.base_address) + temporary_refs;
    };
    std::vector<GuestAddr> pending;
    const auto order_detach = [&](GuestAddr base, const auto& visit) -> void {
        if (!reachable.insert(base).second || !name_for_base(base)) return;
        const auto edges = m_import_dependencies.find(base);
        if (edges != m_import_dependencies.end()) {
            for (GuestAddr dependency : edges->second) visit(dependency, visit);
        }
        pending.push_back(base);
    };
    const auto outer_detach_count = m_detaching_modules.size();
    {
        // Exclusive from the choice through m_detaching_modules: a reference
        // taken without the loader lock lands before the choice sees it, or
        // finds the module detaching and waits for the loader lock.
        std::unique_lock<HostRwLock> tables(m_tables_mutex);
        // Keep everything reachable from an explicit reference, a pin, or the
        // executable. Counting incoming imports alone would leak import cycles.
        visit_dependencies(main_module_base_, visit_dependencies);
        for (GuestAddr base : m_detaching_modules) {
            visit_dependencies(base, visit_dependencies);
        }
        for (const auto& [key, info] : modules_by_name_) {
            const auto* life = info.is_pe_backed() ? nullptr
                                                  : registry_.dll_lifecycle(info.name);
            if (info.pinned || info.state != ModuleInfo::State::Loaded ||
                has_explicit_reference(info, 0) ||
                (!info.is_pe_backed() && (life == nullptr || !life->unloads_on_last_free))) {
                visit_dependencies(info.base_address, visit_dependencies);
            }
        }
        if (first != 0) order_detach(first, order_detach);
        for (const auto& [key, info] : modules_by_name_) {
            order_detach(info.base_address, order_detach);
        }
        if (pending.empty()) return;

        m_detaching_modules.insert(m_detaching_modules.end(), pending.begin(), pending.end());
        // A module's identity remains visible to its detach and unload
        // notification callbacks until the image is actually unmapped.
        for (GuestAddr base : pending) ++modules_by_name_.at(*name_for_base(base)).ref_count;
    }
    const auto keep_if_referenced = [&](GuestAddr base, const ModuleInfo& info) {
        std::shared_lock<HostRwLock> tables(m_tables_mutex);
        if (info.pinned || has_explicit_reference(info, 1)) {
            visit_dependencies(base, visit_dependencies);
        }
    };

    // Reverse postorder runs importers' detach handlers while all their
    // imports (including peers in a cycle) are still mapped.
    reachable.clear();
    for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
        auto& info = modules_by_name_.at(*name_for_base(*it));
        keep_if_referenced(*it, info);
        if (reachable.contains(*it)) continue;
        detach_module(info);
        // Preserve the existing fallback for a worker still executing inside
        // this DLL after its detach handler had the opportunity to stop it.
        if (info.is_pe_backed() && thread_still_inside_image(*it, info.image_end)) {
            fprintf(stderr, "[module] FreeLibrary \"%s\" @ 0x%llx kept mapped: "
                            "another thread is still executing it\n",
                    info.name.c_str(), static_cast<unsigned long long>(*it));
            std::unique_lock<HostRwLock> tables(m_tables_mutex);
            info.pinned = true;
        }
        keep_if_referenced(*it, info);
    }
    for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
        if (!reachable.contains(*it)) {
            unmap_module(*it);
            continue;
        }
        std::unique_lock<HostRwLock> tables(m_tables_mutex);
        auto& info = modules_by_name_.at(*name_for_base(*it));
        --info.ref_count;
        if (info.pinned && info.ref_count == 0) ++info.ref_count;
        sync_loader_entry(info);
    }
    {
        std::unique_lock<HostRwLock> tables(m_tables_mutex);
        m_detaching_modules.resize(outer_detach_count);
    }
    set_last_error(last_error);
}

void ModuleManager::detach_module(ModuleInfo& info) {
    if (!info.is_pe_backed()) {
        const auto* life = registry_.dll_lifecycle(info.name);
        if (life != nullptr && life->process_detach) life->process_detach(info.base_address);
        return;
    }
    if (m_guest_call && info.entry_point != 0 && info.dllmain_called) {
        constexpr u64 DLL_PROCESS_DETACH = 0;
        EntryContextScope entry_scope(*this, info.entry_actctx);
        u64 args[3] = {
            static_cast<u64>(info.base_address),
            DLL_PROCESS_DETACH,
            0,
        };
        // Logged at the same volume as the DLL_PROCESS_ATTACH sites. A detach
        // runs the guest CRT's uninitializers, which tears down process-wide
        // CRT state (lowio's __pioinfo, locale, cached module handles); a
        // later attach that reuses that state faults. Without this line the
        // teardown is invisible in a loader trace and looks like memory being
        // clobbered by an unrelated path.
        if (module_diag_enabled()) {
            fprintf(stderr,
                    "[loader] DllMain BEGIN \"%s\" entry=0x%llx reason=DETACH\n",
                    info.name.c_str(),
                    static_cast<unsigned long long>(info.entry_point));
        }
        (void)m_guest_call(info.entry_point, args, 3, info.bitness == 64);
        if (module_diag_enabled()) {
            fprintf(stderr,
                    "[loader] DllMain END   \"%s\" reason=DETACH\n",
                    info.name.c_str());
        }
        info.dllmain_called = false;
    }
}

void ModuleManager::unmap_module(GuestAddr base) {
    const auto* name = name_for_base(base);
    if (!name) return;
    const std::string key = *name;
    auto& info = modules_by_name_.at(key);
    if (info.is_pe_backed()) {
        notify_dll(2, info.path, info.name,
                   info.base_address,
                   static_cast<usize>(info.image_end -
                                      info.base_address));
        unpublish_loader_entry(info);
        // The loader owns static PE TLS.  Its index and each thread's data
        // block cease to exist with the loaded image instance, not on a later
        // LoadLibrary that happens to reuse the same base.
        release_dll_tls_slots_in_range(info.base_address,
                                       info.image_end);
        if (info.image_unmapped) {
            // The view the program put at the module's base goes instead; any
            // other view of its own stays.
            if (m_unmap_view) m_unmap_view(info.base_address);
        } else if (m_pe_loader) {
            pe::LoadedImage unload_img{};
            unload_img.image_base = info.base_address;
            unload_img.image_end = info.image_end;
            unload_img.sections = info.mapped_sections;
            unload_img.header_size = info.mapped_header_size;
            m_pe_loader->unload(unload_img);
        }
    } else if (m_memory != nullptr) {
        (void)m_memory->unmap_region(base, info.synthetic_size);
    }
    {
        std::unique_lock<HostRwLock> tables(m_tables_mutex);
        base_to_name_.erase(base);
        modules_by_name_.erase(key);
    }
    release_import_dependencies(base);
}

} // namespace vitreo::winapi::ntdll
