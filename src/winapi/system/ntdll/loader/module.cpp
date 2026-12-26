/// @file module.cpp
/// @brief Implementation of module management APIs (WIN32-033)

#include "module.hpp"
#include "module_internal.hpp"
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

namespace vitreo::winapi::inline ntdll {

namespace {

// Kept out-of-line so adding thread-notification bookkeeping does not change
// ModuleManager's ABI. This matters for narrow incremental builds and also
// keeps loader serialization process-wide as Windows specifies.
std::mutex g_module_load_order_mutex;
std::unordered_map<const ModuleManager*, std::vector<std::string>>
    g_module_load_order;

} // namespace







// =============================================================================
// Win32-style Queries
// =============================================================================



GuestAddr ModuleManager::get_proc_address_by_ordinal(GuestAddr module_base,
                                                      u16 ordinal) const {
    // Same shape as get_proc_address: table lookups under the shared table
    // lock, forwarder resolution (which may load) after it is released.
    std::string dll_key;
    bool image_backed = false;
    std::string forwarder;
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
            auto ex = it->second.exports_by_ordinal.find(ordinal);
            if (ex != it->second.exports_by_ordinal.end()) {
                return ex->second;
            }

            auto fwd = it->second.forwarders_by_ordinal.find(ordinal);
            if (fwd != it->second.forwarders_by_ordinal.end()) {
                forwarder = fwd->second;
            }
        }
    }

    std::string dll_with_ext = ModuleManager::thunk_registry_dll_key(dll_key);

    if (image_backed) {
        if (!forwarder.empty()) {
            const GuestAddr target = resolve_forwarded_export(forwarder, 0, module_base);
            if (target != 0) {
                return target;
            }
        }

        auto thunk = registry_.get_thunk_address(dll_with_ext, ordinal);
        if (thunk.is_ok()) {
            return registry_.guest_entry(thunk.value());
        }
        // A data export (a variable, not a thunk) by its ordinal.
        if (const GuestAddr data = registry_.lookup_data_export(dll_with_ext, ordinal)) {
            return data;
        }

        set_last_error(error_codes::ERROR_PROC_NOT_FOUND);
        return 0;
    }

    auto result = registry_.get_thunk_address(dll_with_ext, ordinal);
    if (result.is_ok()) {
        return registry_.guest_entry(result.value());
    }
    if (const GuestAddr data = registry_.lookup_data_export(dll_with_ext, ordinal)) {
        return data;
    }

    set_last_error(error_codes::ERROR_PROC_NOT_FOUND);
    return 0;
}


ModuleManager::ModuleAtAddr ModuleManager::module_for_address(GuestAddr addr) const {
    if (addr == 0) return {};
    // The returned pointer is a map node: stable across a rehash, gone on
    // FreeLibrary (the guest's own race on Windows as well).
    std::shared_lock<HostRwLock> tables(m_tables_mutex);
    for (const auto& [name, info] : modules_by_name_) {
        (void)name;
        // RtlPcToFileHeader searches mapped images, including a DLL while
        // its imports bind or its TLS/DllMain initialization is executing.
        // https://learn.microsoft.com/en-us/windows/win32/api/winnt/nf-winnt-rtlpctofileheader
        if ((info.state != ModuleInfo::State::Mapping &&
             info.state != ModuleInfo::State::Initializing &&
             info.state != ModuleInfo::State::Loaded) || info.ref_count == 0) continue;
        GuestAddr end = info.image_end;
        if (end == 0) {
            // Synthetic/thunk-backed system DLLs leave image_end=0 but map a
            // SYNTHETIC_MODULE_SLOT_SIZE PE veneer; GetModuleHandleEx(FROM_ADDRESS)
            // on GetProcAddress(kernel32,...) must resolve (loader_contract_probe).
            if (!info.synthetic_image) continue;
            end = info.base_address + info.synthetic_reported_size();
        }
        if (addr >= info.base_address && addr < end) {
            return { &info, static_cast<u32>(addr - info.base_address) };
        }
    }
    return {};
}

GuestAddr ModuleManager::reserve_dynamic_base(usize image_size) {
    // Pad the requested image size to the 16 MB stride we historically
    // used so adjacent dynamic loads still get well-separated bases.
    constexpr usize STRIDE = 0x01000000;
    const usize padded =
        (image_size + STRIDE - 1) & ~(STRIDE - 1);
    std::lock_guard<std::mutex> reservation(m_dynamic_base_mutex);

    if (m_memory == nullptr) {
        GuestAddr addr = m_next_dynamic_base;
        m_next_dynamic_base += padded;
        return addr;
    }

    GuestAddr gap = m_memory->find_free_gap(m_next_dynamic_base, padded);
    if (gap == 0) {
        // No room past the bump pointer -- search from the very bottom of
        // the dynamic-load arena. As a last resort, fall back to the old
        // bump behaviour so the caller can fail with a meaningful error.
        gap = m_memory->find_free_gap(m_dynamic_base_start, padded);
    }
    if (gap == 0) {
        GuestAddr addr = m_next_dynamic_base;
        m_next_dynamic_base += padded;
        return addr;
    }

    m_next_dynamic_base = gap + padded;
    return gap;
}

bool ModuleManager::grow_thread_tls_array(ThreadTeb& thread,
                                          u32 new_capacity) {
    // Windows sizes TEB.ThreadLocalStoragePointer to the process's implicit
    // TLS index count and, when a later load needs a higher index, gives
    // every existing thread a larger vector with the old entries copied
    // (LoadLibrary of a DLL with IMAGE_TLS_DIRECTORY, Vista and later).
    if (m_memory == nullptr) return false;
    const usize ptr_bytes = thread.bitness == 64 ? 8u : 4u;
    const GuestAddr field = thread.teb_addr + (thread.bitness == 64 ? 0x58u : 0x2Cu);
    const GuestAddr old_array = thread.bitness == 64
        ? static_cast<GuestAddr>(m_memory->read_u64(field).value_or(0))
        : static_cast<GuestAddr>(m_memory->read_u32(field).value_or(0));

    // Whole host pages: see round_up_host_page.
    const usize bytes = static_cast<usize>(
        round_up_host_page(static_cast<u64>(new_capacity) * ptr_bytes));
    const GuestAddr search_start =
        m_memory->placement_floor(round_up_host_page(m_next_tls_data));
    const GuestAddr array =
        m_memory->find_free_gap(search_start, bytes, kLinearHostPageSize);
    if (array == 0 ||
        (thread.bitness == 32 && array + bytes > 0x100000000ULL) ||
        m_memory->map_region(array, bytes, MemoryProtection::ReadWrite).is_err()) {
        return false;
    }
    m_next_tls_data = array + bytes;

    if (old_array != 0) {
        std::vector<u8> entries(static_cast<usize>(thread.tls_capacity) * ptr_bytes);
        if (m_memory->read_bytes(old_array, entries.data(), entries.size()).is_err() ||
            m_memory->write_bytes(array, entries.data(), entries.size()).is_err()) {
            (void)m_memory->unmap_region(array, bytes);
            return false;
        }
    }
    const bool published = thread.bitness == 64
        ? m_memory->write_u64(field, array).is_ok()
        : m_memory->write_u32(field, static_cast<u32>(array)).is_ok();
    if (!published) {
        (void)m_memory->unmap_region(array, bytes);
        return false;
    }
    thread.grown_arrays.emplace_back(array, bytes);
    thread.tls_capacity = static_cast<u32>(bytes / ptr_bytes);
    return true;
}

void ModuleManager::register_thread_teb(GuestAddr teb_addr, u32 bitness,
                                        u32 tls_capacity) {
    if (teb_addr == 0 || (bitness != 32 && bitness != 64)) return;
    std::lock_guard<std::mutex> lock(m_tls_mutex);
    auto entry = std::find_if(
        m_thread_tebs.begin(), m_thread_tebs.end(),
        [teb_addr](const ThreadTeb& entry) {
            return entry.teb_addr == teb_addr;
        });
    if (entry == m_thread_tebs.end()) {
        ThreadTeb added{teb_addr, bitness};
        added.tls_capacity = std::max(tls_capacity, kMinTlsArrayCapacity);
        m_thread_tebs.push_back(std::move(added));
        entry = std::prev(m_thread_tebs.end());
    }
    // A re-registration keeps the recorded capacity: it already reflects any
    // growth. A thread whose vector was allocated before a DLL raised the
    // index range gets a larger vector before its slots are repaired below.
    if (entry->tls_capacity < m_tls_array_capacity &&
        !grow_thread_tls_array(*entry, m_tls_array_capacity)) {
        fprintf(stderr,
                "[module] register_thread_teb: could not grow TLS vector of "
                "teb=0x%llx to %u entries\n",
                static_cast<unsigned long long>(teb_addr), m_tls_array_capacity);
    }
    const u32 thread_capacity = entry->tls_capacity;
    // Thread creation snapshots the currently loaded static-TLS modules before
    // registering its TEB.  A DLL can be loaded between those two operations.
    // Loader callbacks also synchronize their active CPU's TEB through this
    // path, so an already-registered TEB must still have missing slots repaired.
    // Close both gaps while holding the same lock as setup_dll_tls().
    GuestAddr tls_array = 0;
    if (m_memory != nullptr) {
        if (bitness == 64) {
            const auto array = m_memory->read_u64(teb_addr + 0x58);
            if (array.is_ok()) {
                tls_array = static_cast<GuestAddr>(array.value());
            }
        } else {
            const auto array = m_memory->read_u32(teb_addr + 0x2C);
            if (array.is_ok()) {
                tls_array = static_cast<GuestAddr>(array.value());
            }
        }
    }

    if (tls_array != 0) {
        for (DllTlsSlot& slot : m_dll_tls_slots) {
            if (slot.bitness != bitness) continue;
            if (slot.slot_index >= thread_capacity) continue;

            const GuestAddr slot_addr = tls_array +
                static_cast<GuestAddr>(slot.slot_index) *
                    (bitness == 64 ? 8u : 4u);
            const u64 existing = bitness == 64
                ? m_memory->read_u64(slot_addr).value_or(0)
                : static_cast<u64>(m_memory->read_u32(slot_addr).value_or(0));
            if (existing != 0) continue;

            u64 block_size = slot.template_size + slot.zero_fill;
            if (block_size == 0) block_size = 256;
            // Whole host pages: see round_up_host_page.
            const usize allocation_size =
                static_cast<usize>(round_up_host_page(block_size));
            const GuestAddr search_start =
                m_memory->placement_floor(round_up_host_page(m_next_tls_data));
            const GuestAddr block = m_memory->find_free_gap(
                search_start, allocation_size, kLinearHostPageSize);
            if (block == 0 ||
                m_memory->map_region(block, allocation_size,
                                     MemoryProtection::ReadWrite).is_err()) {
                continue;
            }
            m_next_tls_data = block + allocation_size;

            bool initialized = true;
            if (slot.template_size > 0) {
                std::vector<u8> bytes(static_cast<usize>(slot.template_size));
                initialized = m_memory->read_bytes(
                    slot.template_start, bytes.data(), bytes.size()).is_ok() &&
                    m_memory->write_bytes(
                        block, bytes.data(), bytes.size()).is_ok();
            }
            const bool published = initialized &&
                (bitness == 64
                    ? m_memory->write_u64(slot_addr, block).is_ok()
                    : m_memory->write_u32(
                          slot_addr, static_cast<u32>(block)).is_ok());
            if (!published) {
                (void)m_memory->unmap_region(block, allocation_size);
                continue;
            }
            slot.owned_blocks.push_back(block);
        }
    }
}

GuestAddr ModuleManager::find_thread_teb(u32 thread_id, u32& bitness) const {
    std::lock_guard<std::mutex> lock(m_tls_mutex);
    if (m_memory == nullptr) return 0;
    for (const ThreadTeb& entry : m_thread_tebs) {
        // TEB.ClientId.UniqueThread: x64 +0x48, x86 +0x24 (winternl.h TEB).
        const u64 owner = entry.bitness == 64
            ? m_memory->read_u64(entry.teb_addr + 0x48).value_or(0)
            : m_memory->read_u32(entry.teb_addr + 0x24).value_or(0);
        if (owner == thread_id) {
            bitness = entry.bitness;
            return entry.teb_addr;
        }
    }
    return 0;
}

void ModuleManager::unregister_thread_teb(GuestAddr teb_addr) {
    if (teb_addr == 0) return;
    std::lock_guard<std::mutex> lock(m_tls_mutex);
    if (m_memory != nullptr) {
        for (const ThreadTeb& entry : m_thread_tebs) {
            if (entry.teb_addr != teb_addr) continue;
            for (const auto& [array, bytes] : entry.grown_arrays) {
                (void)m_memory->unmap_region(array, bytes);
            }
        }
    }
    m_thread_tebs.erase(
        std::remove_if(m_thread_tebs.begin(), m_thread_tebs.end(),
                       [teb_addr](const ThreadTeb& entry) {
                           return entry.teb_addr == teb_addr;
                       }),
        m_thread_tebs.end());
}







u32 ModuleManager::register_dll_notification(
    u32 flags, GuestAddr callback, GuestAddr context, GuestAddr* cookie) {
    constexpr u32 STATUS_SUCCESS = 0x00000000u;
    constexpr u32 STATUS_INVALID_PARAMETER = 0xC000000Du;
    if (flags != 0 || callback == 0 || cookie == nullptr) {
        return STATUS_INVALID_PARAMETER;
    }
    std::lock_guard<std::mutex> lock(m_dll_notification_mutex);
    const GuestAddr value = m_next_dll_notification_cookie++;
    m_dll_notifications.push_back({value, callback, context});
    *cookie = value;
    VITREO_TRACE(
        "[loader] LdrRegisterDllNotification callback=0x%llx "
        "context=0x%llx cookie=0x%llx\n",
        static_cast<unsigned long long>(callback),
        static_cast<unsigned long long>(context),
        static_cast<unsigned long long>(value));
    return STATUS_SUCCESS;
}

u32 ModuleManager::unregister_dll_notification(GuestAddr cookie) {
    constexpr u32 STATUS_SUCCESS = 0x00000000u;
    constexpr u32 STATUS_DLL_NOT_FOUND = 0xC0000135u;
    std::lock_guard<std::mutex> lock(m_dll_notification_mutex);
    const auto it = std::find_if(
        m_dll_notifications.begin(), m_dll_notifications.end(),
        [cookie](const DllNotificationRegistration& registration) {
            return registration.cookie == cookie;
        });
    if (it == m_dll_notifications.end()) return STATUS_DLL_NOT_FOUND;
    m_dll_notifications.erase(it);
    VITREO_TRACE(
        "[loader] LdrUnregisterDllNotification cookie=0x%llx -> success\n",
        static_cast<unsigned long long>(cookie));
    return STATUS_SUCCESS;
}

pe::PeLoader::PreImportCallback ModuleManager::make_pre_import_callback(
    std::string full_name, std::string base_name) {
    return [this, full_name = std::move(full_name),
            base_name = std::move(base_name)](
               GuestAddr image_base, usize image_size, bool) {
        notify_dll(1, full_name, base_name, image_base, image_size);
    };
}


bool ModuleManager::detaching_locked(GuestAddr base) const {
    return std::find(m_detaching_modules.begin(), m_detaching_modules.end(), base) !=
           m_detaching_modules.end();
}

u32 ModuleManager::import_reference_count_locked(GuestAddr base) const {
    const auto incoming = m_import_references.find(base);
    return incoming == m_import_references.end() ? 0 : incoming->second;
}

bool ModuleManager::referenceable_without_loader_lock(const ModuleInfo& info) const {
    return info.state == ModuleInfo::State::Loaded && info.ref_count != 0 &&
           !detaching_locked(info.base_address);
}

std::optional<bool> ModuleManager::acquire_module_reference_locked(GuestAddr module_base,
                                                                   bool pin,
                                                                   bool loader_held) {
    const std::string* dll_name = name_for_base(module_base);
    auto it = dll_name ? modules_by_name_.find(*dll_name) : modules_by_name_.end();
    if (it != modules_by_name_.end() && !loader_held && detaching_locked(module_base)) {
        return std::nullopt;
    }
    // A module that is still being loaded is already in the load-order
    // list: its own DllMain or TLS callback may take a reference to it (the
    // .NET Framework's clr.dll pins itself with GetModuleHandleExW(
    // FROM_ADDRESS | PIN, its base) in DLL_PROCESS_ATTACH). The loading
    // thread holds the loader lock; another thread waits for it and then
    // finds the module loaded (or gone).
    const bool loading = it != modules_by_name_.end() &&
                         (it->second.state == ModuleInfo::State::Mapping ||
                          it->second.state == ModuleInfo::State::Initializing);
    if (loading && !loader_held) return std::nullopt;
    if (it == modules_by_name_.end() ||
        (it->second.state != ModuleInfo::State::Loaded && !loading) ||
        it->second.ref_count == 0) {
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
        return false;
    }

    ++it->second.ref_count;
    if (pin) {
        it->second.pinned = true;
    }
    // After the pin, so the entry shows it (LoadCount -1).
    sync_loader_entry(it->second);
    return true;
}

bool ModuleManager::acquire_module_reference(GuestAddr module_base, bool pin) {
    {
        // Exclusive: two GetModuleHandleEx callers must not both ++ref_count
        // on a stale read.
        std::unique_lock<HostRwLock> tables(m_tables_mutex);
        if (const auto done = acquire_module_reference_locked(module_base, pin, false)) {
            return *done;
        }
    }
    std::lock_guard<ntdll::LoaderLock> loader_guard(m_loader_mutex);
    std::unique_lock<HostRwLock> tables(m_tables_mutex);
    return *acquire_module_reference_locked(module_base, pin, true);
}

void ModuleManager::release_dll_tls_slots_in_range(GuestAddr base,
                                                   GuestAddr end) {
    std::lock_guard<std::mutex> lock(m_tls_mutex);
    for (auto it = m_dll_tls_slots.begin(); it != m_dll_tls_slots.end();) {
        if (it->template_start >= base && it->template_start < end) {
            // Static PE TLS belongs to the loaded image instance.  Leaving
            // these mappings alive across FreeLibrary/LoadLibrary cycles both
            // exposes stale storage through each TEB and leaks one block per
            // extant thread on every reload.
            for (const ThreadTeb& thread : m_thread_tebs) {
                if (thread.bitness != it->bitness) continue;
                GuestAddr tls_array = 0;
                if (it->bitness == 64) {
                    auto array = m_memory->read_u64(thread.teb_addr + 0x58);
                    if (array.is_ok()) {
                        tls_array = static_cast<GuestAddr>(array.value());
                    }
                    if (tls_array != 0) {
                        (void)m_memory->write_u64(
                            tls_array + it->slot_index * 8u, 0);
                    }
                } else {
                    auto array = m_memory->read_u32(thread.teb_addr + 0x2C);
                    if (array.is_ok()) {
                        tls_array = static_cast<GuestAddr>(array.value());
                    }
                    if (tls_array != 0) {
                        (void)m_memory->write_u32(
                            tls_array + it->slot_index * 4u, 0);
                    }
                }
            }
            for (GuestAddr block : it->owned_blocks) {
                if (block == 0 || it->allocation_size == 0) continue;
                (void)m_memory->unmap_region(block, it->allocation_size);
                m_next_tls_data = std::min(m_next_tls_data, block);
            }
            m_free_tls_indices.push_back(it->slot_index);
            it = m_dll_tls_slots.erase(it);
        } else {
            ++it;
        }
    }
}



bool ModuleManager::disable_thread_library_calls(GuestAddr module_base) {
    std::shared_lock<HostRwLock> tables(m_tables_mutex);
    // Measured (tests/oracle_data/ldr_modules_probe): a handle that is no
    // loaded module's base fails with STATUS_DLL_NOT_FOUND, which
    // DisableThreadLibraryCalls reports as ERROR_MOD_NOT_FOUND; a module with
    // static TLS succeeds without effect (its thread notifications continue,
    // Flags gains no DontCallForThreads) and the last error is untouched.
    auto name_it = base_to_name_.find(module_base);
    if (module_base == 0 || name_it == base_to_name_.end()) {
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
        return false;
    }
    auto module_it = modules_by_name_.find(name_it->second);
    if (module_it == modules_by_name_.end() || module_it->second.ref_count == 0) {
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
        return false;
    }
    if (module_it->second.tls_dir_rva != 0) {
        return true;
    }
    module_it->second.thread_notifications_disabled = true;
    sync_loader_entry(module_it->second);
    return true;
}

ModuleManager::ProcessInitializationScope::ProcessInitializationScope(
    ModuleManager& manager)
    : manager_(manager), loader_lock_(manager.m_loader_mutex) {
    std::lock_guard<std::mutex> lock(manager_.m_process_initialization_mutex);
    ++manager_.m_process_initialization_depth;
}

ModuleManager::ProcessInitializationScope::~ProcessInitializationScope() {
    bool complete = false;
    {
        std::lock_guard<std::mutex> lock(manager_.m_process_initialization_mutex);
        complete = --manager_.m_process_initialization_depth == 0;
    }
    if (complete) manager_.m_process_initialization_cv.notify_all();
}

ModuleManager::ProcessInitializationScope
ModuleManager::begin_process_initialization() {
    return ProcessInitializationScope(*this);
}

bool ModuleManager::wait_for_process_initialization(
    const std::function<bool()>& continue_waiting) {
    for (;;) {
        // Suspend/SetThreadContext/TerminateThread must remain serviceable
        // while a worker is waiting for the loader, before any guest callback.
        if (!continue_waiting()) return false;
        std::unique_lock<std::mutex> lock(m_process_initialization_mutex);
        if (m_process_initialization_depth == 0) return true;
        m_process_initialization_cv.wait_for(lock, std::chrono::milliseconds(5));
    }
}

void ModuleManager::notify_thread_attach() {
    std::lock_guard<ntdll::LoaderLock> loader_guard(m_loader_mutex);
    if (!m_guest_call) return;

    // Microsoft documents DLL entry-point calls as process-wide serialized
    // and in the context of the newly-created thread. Keep the lock recursive
    // because a legal Kernel32 call made by DllMain can re-enter loader-facing
    // code on this same thread.

    // Snapshot keys: guest callbacks may mutate the module table, and holding
    // unordered-map iterators across guest execution would be invalid.
    std::vector<std::string> load_order;
    {
        std::lock_guard<std::mutex> load_order_lock(
            g_module_load_order_mutex);
        load_order = g_module_load_order[this];
    }
    constexpr u64 DLL_THREAD_ATTACH_REASON = 2;
    for (const std::string& key : load_order) {
        // Copy everything used after the callback boundary, under the table
        // lock: a callback can LoadLibrary and rehash modules_by_name_, and so
        // can another thread's LoadLibrary right now.
        GuestAddr base = 0;
        GuestAddr entry = 0;
        u32 bitness = 0;
        u32 tls_rva = 0;
        bool notifications_disabled = false;
        std::string path;
        std::shared_ptr<const EntryActivationContext> entry_actctx;
        {
            std::shared_lock<HostRwLock> tables(m_tables_mutex);
            auto it = modules_by_name_.find(key);
            if (it == modules_by_name_.end()) continue;

            const ModuleInfo& current = it->second;
            if (current.state != ModuleInfo::State::Loaded ||
                current.ref_count == 0 ||
                !current.dllmain_called || !current.is_pe_backed() ||
                current.base_address == main_module_base_) {
                continue;
            }
            base = current.base_address;
            entry = current.entry_point;
            bitness = current.bitness;
            tls_rva = current.tls_dir_rva;
            notifications_disabled = current.thread_notifications_disabled;
            path = current.path;
            entry_actctx = current.entry_actctx;
        }
        // Thread notifications run under the module's entry-point context,
        // whatever the thread itself has active.
        EntryContextScope entry_scope(*this, entry_actctx);

        // DisableThreadLibraryCalls fails for modules with static TLS, so TLS
        // callbacks are never suppressed by that optimization.
        if (tls_rva != 0) {
            fire_tls_callbacks(base, bitness, base + tls_rva,
                               DLL_THREAD_ATTACH_REASON, path.c_str());
        }
        if (entry != 0 && !notifications_disabled) {
            const u64 args[3] = {base, DLL_THREAD_ATTACH_REASON, 0};
            (void)m_guest_call(entry, args, 3, bitness == 64);
        }
    }
    // The EXE is never called at its entry point for thread notifications,
    // but its TLS callbacks are -- after every DLL's (measured order "aA").
    if (main_module_tls_rva_ != 0 && main_module_base_ != 0) {
        fire_tls_callbacks(main_module_base_, main_module_bitness_,
                           main_module_base_ + main_module_tls_rva_,
                           DLL_THREAD_ATTACH_REASON, main_module_path_.c_str());
    }
}

void ModuleManager::notify_thread_detach() {
    std::lock_guard<ntdll::LoaderLock> loader_guard(m_loader_mutex);
    if (!m_guest_call) return;

    // A cleanly exiting Windows thread receives loader notifications while
    // its TEB and TLS storage still exist. Loader notifications are serialized
    // process-wide, just like DLL_THREAD_ATTACH.

    std::vector<std::string> load_order;
    {
        std::lock_guard<std::mutex> load_order_lock(
            g_module_load_order_mutex);
        load_order = g_module_load_order[this];
    }

    constexpr u64 DLL_THREAD_DETACH_REASON = 3;
    for (auto order_it = load_order.rbegin();
         order_it != load_order.rend(); ++order_it) {
        GuestAddr base = 0;
        GuestAddr entry = 0;
        u32 bitness = 0;
        u32 tls_rva = 0;
        bool notifications_disabled = false;
        std::string path;
        std::shared_ptr<const EntryActivationContext> entry_actctx;
        {
            std::shared_lock<HostRwLock> tables(m_tables_mutex);
            auto it = modules_by_name_.find(*order_it);
            if (it == modules_by_name_.end()) continue;

            const ModuleInfo& current = it->second;
            if (current.state != ModuleInfo::State::Loaded ||
                current.ref_count == 0 ||
                !current.dllmain_called || !current.is_pe_backed() ||
                current.base_address == main_module_base_) {
                continue;
            }
            base = current.base_address;
            entry = current.entry_point;
            bitness = current.bitness;
            tls_rva = current.tls_dir_rva;
            notifications_disabled = current.thread_notifications_disabled;
            path = current.path;
            entry_actctx = current.entry_actctx;
        }
        // Thread notifications run under the module's entry-point context,
        // whatever the thread itself has active.
        EntryContextScope entry_scope(*this, entry_actctx);

        // Windows runs TLS deinitializers before the DLL entry point while the
        // exiting thread's static TLS vector is still valid.
        if (tls_rva != 0) {
            fire_tls_callbacks(base, bitness, base + tls_rva,
                               DLL_THREAD_DETACH_REASON, path.c_str());
        }
        if (entry != 0 && !notifications_disabled) {
            const u64 args[3] = {base, DLL_THREAD_DETACH_REASON, 0};
            (void)m_guest_call(entry, args, 3, bitness == 64);
        }
    }
    // EXE TLS callbacks run after the DLLs' detach notifications too
    // (measured order "dD"): this is where MSVC's __dyn_tls_dtor runs the
    // EXE's thread_local destructors.
    if (main_module_tls_rva_ != 0 && main_module_base_ != 0) {
        fire_tls_callbacks(main_module_base_, main_module_bitness_,
                           main_module_base_ + main_module_tls_rva_,
                           DLL_THREAD_DETACH_REASON, main_module_path_.c_str());
    }
}

void ModuleManager::notify_process_detach(const std::function<bool()>& should_stop) {
    // Learn ExitProcess: "The entry-point functions of all loaded dynamic-link
    // libraries (DLLs) are called with DLL_PROCESS_DETACH." Measured on
    // Windows 11 (loader_contract_probe.expected "== exit"): reverse load
    // order, TLS then DllMain, and lpvReserved is non-NULL.
    if (!m_guest_call) return;
    std::lock_guard<ntdll::LoaderLock> loader_guard(m_loader_mutex);

    std::vector<std::string> load_order;
    {
        std::lock_guard<std::mutex> load_order_lock(
            g_module_load_order_mutex);
        load_order = g_module_load_order[this];
    }

    constexpr u64 DLL_PROCESS_DETACH_REASON = 0;
    // Non-NULL reserved marks process termination (vs FreeLibrary unload).
    constexpr u64 kProcessTerminating = 1;
    for (auto order_it = load_order.rbegin();
         order_it != load_order.rend(); ++order_it) {
        if (should_stop()) break;
        auto it = modules_by_name_.find(*order_it);
        if (it == modules_by_name_.end()) continue;

        ModuleInfo& current = it->second;
        if (current.state != ModuleInfo::State::Loaded ||
            !current.dllmain_called || !current.is_pe_backed() ||
            current.base_address == main_module_base_) {
            continue;
        }

        const GuestAddr base = current.base_address;
        const GuestAddr entry = current.entry_point;
        const u32 bitness = current.bitness;
        const u32 tls_rva = current.tls_dir_rva;
        const std::string path = current.path;
        EntryContextScope entry_scope(*this, current.entry_actctx);

        if (tls_rva != 0) {
            fire_tls_callbacks(base, bitness, base + tls_rva,
                               DLL_PROCESS_DETACH_REASON, path.c_str(), should_stop);
            if (should_stop()) break;
        }
        if (entry != 0) {
            const u64 args[3] = {base, DLL_PROCESS_DETACH_REASON,
                                 kProcessTerminating};
            (void)m_guest_call(entry, args, 3, bitness == 64);
            if (should_stop()) break;
            current.dllmain_called = false;
        }
    }
}

void ModuleManager::record_module_load_order(std::string_view key) {
    std::lock_guard<std::mutex> lock(g_module_load_order_mutex);
    auto& order = g_module_load_order[this];
    if (std::find(order.begin(), order.end(), key) == order.end()) {
        order.emplace_back(key);
    }
}

const std::string* ModuleManager::module_path(GuestAddr module_base) const {
    if (module_base == 0 || module_base == main_module_base_) {
        return &main_module_path_;
    }
    std::shared_lock<HostRwLock> tables(m_tables_mutex);
    const std::string* dll_name = name_for_base(module_base);
    if (!dll_name) return nullptr;
    auto it = modules_by_name_.find(*dll_name);
    return it == modules_by_name_.end() ? nullptr : &it->second.path;
}

u32 ModuleManager::get_module_filename(GuestAddr module_base,
                                        char* buffer, u32 size) const {
    if (!buffer || size == 0) {
        return 0;
    }

    // 0 / main module base → main exe path
    const std::string* path = nullptr;
    // Held through the copy below: `path` points into the table.
    std::shared_lock<HostRwLock> tables(m_tables_mutex);
    if (module_base == 0 || module_base == main_module_base_) {
        path = &main_module_path_;
    } else {
        const std::string* dll_name = name_for_base(module_base);
        if (!dll_name) {
            set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
            buffer[0] = '\0';
            return 0;
        }
        auto it = modules_by_name_.find(*dll_name);
        if (it == modules_by_name_.end()) {
            set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
            buffer[0] = '\0';
            return 0;
        }
        path = &it->second.path;
    }

    u32 copy_len = static_cast<u32>(path->size());
    if (copy_len >= size) {
        // Truncate -- Windows behaviour: fills buffer, no NUL, returns size
        std::memcpy(buffer, path->data(), size);
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        return size;
    }

    std::memcpy(buffer, path->data(), copy_len);
    buffer[copy_len] = '\0';
    // Success leaves the last error to the caller: GetModuleFileNameA/W set
    // ERROR_SUCCESS when the name fits, but the other exports built on this
    // (K32GetModuleFileNameEx, QueryFullProcessImageName, SearchPath, ...)
    // leave it untouched (measured on Windows 11:
    // last_error_on_success_probe.expected).
    return copy_len;
}

std::vector<GuestAddr> ModuleManager::get_all_module_handles() const {
    auto snapshot = snapshot_loaded_modules();
    std::vector<GuestAddr> handles;
    handles.reserve(snapshot.modules.size());
    for (const auto& module : snapshot.modules) handles.push_back(module.base);
    return handles;
}

ProcessModuleSnapshot ModuleManager::snapshot_loaded_modules() const {
    ProcessModuleSnapshot snapshot{m_is_64bit_process, {}};

    // Remaining modules in recorded load order (not unordered_map iteration).
    std::vector<std::string> load_order;
    {
        std::lock_guard<std::mutex> lock(g_module_load_order_mutex);
        auto it = g_module_load_order.find(this);
        if (it != g_module_load_order.end()) {
            load_order = it->second;
        }
    }
    std::shared_lock<HostRwLock> tables(m_tables_mutex);
    snapshot.modules.reserve(modules_by_name_.size() + 1);
    std::unordered_set<GuestAddr> seen;
    const auto append = [&](const ModuleInfo& info) {
        if (info.state != ModuleInfo::State::Loaded || info.ref_count == 0 ||
            !seen.insert(info.base_address).second) return;
        const auto size = info.synthetic_image ? info.synthetic_reported_size()
            : info.image_end > info.base_address
                ? info.image_end - info.base_address : 0;
        snapshot.modules.push_back(LoadedModuleSnapshot{
            info.base_address, static_cast<u32>(size), info.entry_point, info.path});
    };

    // The main executable is first in the loader's load-order list.
    if (main_module_base_ != 0) {
        const auto* key = name_for_base(main_module_base_);
        auto it = key ? modules_by_name_.find(*key) : modules_by_name_.end();
        if (it != modules_by_name_.end()) {
            append(it->second);
        } else {
            seen.insert(main_module_base_);
            snapshot.modules.push_back(LoadedModuleSnapshot{
                main_module_base_, 0, 0, main_module_path_});
        }
    }
    for (const auto& key : load_order) {
        auto it = modules_by_name_.find(key);
        if (it != modules_by_name_.end()) append(it->second);
    }
    for (const auto& [name, info] : modules_by_name_) append(info);
    return snapshot;
}

const ModuleInfo* ModuleManager::get_module_info_by_handle(GuestAddr module_base) const {
    // Special case: 0 or main module base
    if (module_base == 0) {
        module_base = main_module_base_;
    }

    // Look up by base address
    std::shared_lock<HostRwLock> tables(m_tables_mutex);
    const std::string* dll_name = name_for_base(module_base);
    if (!dll_name) {
        return nullptr;
    }

    auto it = modules_by_name_.find(*dll_name);
    if (it == modules_by_name_.end()) {
        return nullptr;
    }

    return &it->second;
}

// =============================================================================
// Private Helpers
// =============================================================================

bool ModuleManager::resource_directory_for_base(GuestAddr base, u32& rva_out,
                                                u32& size_out,
                                                GuestAddr* untagged_base_out) const {
    // AS_DATAFILE / AS_IMAGE_RESOURCE handles carry LDR_IS_DATAFILE (bit 0)
    // or LDR_IS_IMAGEMAPPING (bit 1). Strip them for lookup and for RVA math.
    const GuestAddr tagged = base;
    const GuestAddr untagged = base & ~static_cast<GuestAddr>(3u);
    if (untagged_base_out) *untagged_base_out = untagged;

    std::shared_lock<HostRwLock> tables(m_tables_mutex);
    auto df = data_file_mappings_.find(tagged);
    if (df == data_file_mappings_.end() && tagged != untagged) {
        // Callers may pass the untagged base after stripping themselves.
        for (const auto& [h, mapping] : data_file_mappings_) {
            if (mapping.base == untagged) {
                if (mapping.resource_rva == 0) return false;
                rva_out = mapping.resource_rva;
                size_out = mapping.resource_size;
                return true;
            }
        }
    } else if (df != data_file_mappings_.end()) {
        if (df->second.resource_rva == 0) return false;
        rva_out = df->second.resource_rva;
        size_out = df->second.resource_size;
        return true;
    }

    const std::string* dll_name = name_for_base(untagged);
    if (!dll_name) return false;
    auto it = modules_by_name_.find(*dll_name);
    if (it == modules_by_name_.end() || it->second.resource_rva == 0) return false;
    rva_out  = it->second.resource_rva;
    size_out = it->second.resource_size;
    return true;
}

// Caller holds m_tables_mutex (shared) or the loader lock on the load path.
const std::string* ModuleManager::name_for_base(GuestAddr base) const {
    auto it = base_to_name_.find(base);
    if (it == base_to_name_.end()) {
        return nullptr;
    }
    return &it->second;
}

} // namespace vitreo::winapi::ntdll
