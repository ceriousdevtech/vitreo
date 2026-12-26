// SPDX-License-Identifier: LGPL-2.1-only

/// @file construction.cpp
/// @brief ModuleManager construction and loader configuration.
///
/// The constructor, loader-entry publication (publish / sync /
/// unpublish_loader_entry), the provider hooks other subsystems install (path
/// variables, SxS redirection, activation contexts, CRT data), the current
/// directory, and the DLL-directory state behind SetDllDirectory,
/// SetDefaultDllDirectories, AddDllDirectory and RemoveDllDirectory.

#include "module.hpp"
#include "module_internal.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/core/marshaler.hpp"
#include "ipc/ipc_gate.hpp"

#include "core/pe/parser/pe_parser.hpp"
#include "core/pe/imports/api_set_resolver.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "capsule/vfs/filesystem.hpp"
#include "core/memory/x64_high_arena.hpp"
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

// =============================================================================
// Construction
// =============================================================================

ModuleManager::ModuleManager(ThunkRegistry& registry)
    : registry_(registry) {}

void ModuleManager::attach_dynamic_loader(GuestMemory& memory, capsule::Vfs& vfs,
                                          bool is_64bit_process) {
    m_memory = &memory;
    m_vfs = &vfs;
    m_is_64bit_process = is_64bit_process;
    m_pe_loader = std::make_unique<pe::PeLoader>(memory, registry_);
    // The x64 defaults are host-probed: on a host whose own dylibs occupy the
    // preferred 0x7FFA window (x86_64 macOS), the whole three-arena block
    // moves down together. See core/memory/x64_high_arena.hpp.
    m_dynamic_base_start = is_64bit_process
        ? ::vitreo::memory::x64_dynamic_base()
        : 0x18000000ULL;
    m_synthetic_module_arena = is_64bit_process
        ? ::vitreo::memory::x64_synthetic_arena_base()
        : SYNTHETIC_MODULE_BASE_X86;
    const GuestAddr ceiling = memory.maximum_user_address();
    if (is_64bit_process && ceiling != 0 &&
        ceiling < 0x00007FFF'FFFEFFFFULL) {
        // Keep the established layout relative to the top of user space:
        // dynamic DLLs at -24 GiB, thunks at -20 GiB, synthetic modules at
        // -16 GiB. Linear64's smallest window is 512 GiB.
        constexpr GuestAddr kDynamicHeadroom = 0x00000006'00000000ULL;
        constexpr GuestAddr kSyntheticHeadroom = 0x00000004'00000000ULL;
        const GuestAddr user_end = ceiling + 1;
        m_dynamic_base_start =
            (user_end - kDynamicHeadroom) & ~GuestAddr{0xFFFF};
        m_synthetic_module_arena =
            (user_end - kSyntheticHeadroom) & ~GuestAddr{0xFFFF};
    }
    m_next_dynamic_base = m_dynamic_base_start;
}

bool ModuleManager::publish_loader_entry(const ModuleInfo& info) {
    if (m_main_peb == 0) {
        // setup_teb() snapshots modules already registered during process
        // construction. Runtime loads only need incremental publication after
        // run.cpp hands this manager the initialized process PEB.
        return true;
    }
    if (m_memory == nullptr) return false;
    std::lock_guard<std::mutex> list_lock(m_peb_loader_list_mutex);
    pe::TebModuleInfo entry = loader_entry_info(info);
    entry.dynamic_load = true;
    return pe::append_peb_loader_module(
        *m_memory, m_main_peb, m_is_64bit_process, entry);
}

pe::TebModuleInfo ModuleManager::loader_entry_info(const ModuleInfo& info) {
    pe::TebModuleInfo entry{info.base_address, info.path};
    entry.entry_point = info.entry_point;
    // Synthetic modules have no PE image, but they do own their slot; a zero
    // SizeOfImage hides them from every address-to-module lookup.
    entry.size_of_image = info.image_end > info.base_address
        ? info.image_end - info.base_address
        : info.synthetic_reported_size();
    // A thunk-backed module is initialized when it is registered; its Windows
    // counterpart has run DllMain by the time the guest can see it.
    entry.process_attach_called = info.dllmain_called || info.synthetic_image;
    entry.thread_calls_disabled = info.thread_notifications_disabled;
    entry.load_count = info.ref_count;
    entry.pinned = info.pinned;
    return entry;
}

void ModuleManager::sync_loader_entry(const ModuleInfo& info) {
    if (m_main_peb == 0 || m_memory == nullptr) return;
    std::lock_guard<std::mutex> list_lock(m_peb_loader_list_mutex);
    (void)pe::update_peb_loader_module(*m_memory, m_main_peb, m_is_64bit_process,
                                       loader_entry_info(info));
}

void ModuleManager::unpublish_loader_entry(const ModuleInfo& info) {
    if (m_main_peb == 0 || m_memory == nullptr) return;
    std::lock_guard<std::mutex> list_lock(m_peb_loader_list_mutex);
    (void)pe::remove_peb_loader_module(
        *m_memory, m_main_peb, m_is_64bit_process, info.base_address);
}

void ModuleManager::set_path_variable_provider(
    std::function<std::string()> provider) {
    m_path_variable_provider = std::move(provider);
}

void ModuleManager::set_sxs_redirect_provider(
    std::function<std::optional<std::string>(std::string_view)> provider) {
    m_sxs_redirect_provider = std::move(provider);
}

void ModuleManager::set_activation_context_hooks(ActivationContextHooks hooks) {
    m_actctx_hooks = std::move(hooks);
}

ModuleManager::EntryContextScope::EntryContextScope(
    ModuleManager& manager, const std::shared_ptr<const EntryActivationContext>& context)
    : m_manager(manager) {
    if (!m_manager.m_actctx_hooks.push || !m_manager.m_actctx_hooks.pop) return;
    m_cookie = m_manager.m_actctx_hooks.push(context ? context->handle : 0);
    m_active = true;
}

ModuleManager::EntryContextScope::~EntryContextScope() {
    if (m_active) m_manager.m_actctx_hooks.pop(m_cookie);
}

std::shared_ptr<const EntryActivationContext> ModuleManager::capture_entry_activation_context(
    const std::shared_ptr<const sxs::ContextData>& own_context) {
    if (!m_actctx_hooks.adopt || !m_actctx_hooks.capture_current) return nullptr;
    const u32 handle = own_context ? m_actctx_hooks.adopt(own_context) : m_actctx_hooks.capture_current();
    if (handle == 0) return nullptr;
    return std::make_shared<const EntryActivationContext>(handle, m_actctx_hooks.release);
}

std::shared_ptr<const EntryActivationContext> ModuleManager::entry_activation_context_of(GuestAddr base) {
    std::shared_lock<HostRwLock> tables(m_tables_mutex);
    auto name = base_to_name_.find(base);
    if (name == base_to_name_.end()) return nullptr;
    auto it = modules_by_name_.find(name->second);
    return it == modules_by_name_.end() ? nullptr : it->second.entry_actctx;
}

std::optional<u32> ModuleManager::entry_activation_context_handle(GuestAddr value, bool is_address) const {
    GuestAddr base = value;
    if (is_address) {
        const ModuleAtAddr hit = module_for_address(value);
        if (hit.info == nullptr) return std::nullopt;
        base = value - hit.rva;
    }
    std::shared_lock<HostRwLock> tables(m_tables_mutex);
    auto name = base_to_name_.find(base);
    if (name == base_to_name_.end()) return std::nullopt;
    auto it = modules_by_name_.find(name->second);
    if (it == modules_by_name_.end() || it->second.ref_count == 0) return std::nullopt;
    const ModuleInfo& info = it->second;
    if (info.state != ModuleInfo::State::Mapping && info.state != ModuleInfo::State::Initializing &&
        info.state != ModuleInfo::State::Loaded) {
        return std::nullopt;
    }
    return info.entry_actctx ? info.entry_actctx->handle : 0u;
}

void ModuleManager::set_current_directory(std::string_view directory) {
    std::unique_lock<HostRwLock> tables(m_tables_mutex);
    m_current_directory = directory.empty() ? "C:\\" : std::string(directory);
}

void ModuleManager::set_crt_data_resolver(
        std::function<u64(std::string_view)> resolver) {
    m_crt_data_resolver = std::move(resolver);
}

u64 ModuleManager::resolve_crt_data(std::string_view name) const {
    return m_crt_data_resolver ? m_crt_data_resolver(name) : 0;
}

void ModuleManager::set_dll_directory(std::optional<std::string> directory) {
    std::unique_lock<HostRwLock> tables(m_tables_mutex);
    m_dll_directory = std::move(directory);
}

std::optional<std::string> ModuleManager::dll_directory() const {
    std::shared_lock<HostRwLock> tables(m_tables_mutex);
    return m_dll_directory;
}

std::vector<std::pair<u64, std::string>> ModuleManager::user_dll_directories() const {
    std::vector<std::pair<u64, std::string>> dirs;
    {
        std::shared_lock<HostRwLock> tables(m_tables_mutex);
        dirs.assign(m_user_dll_directories.begin(), m_user_dll_directories.end());
    }
    // Cookies are handed out in increasing order; the loader searches the
    // most recently added directory first (ldr_modules_probe "two_userdirs":
    // sub then sub2 added -> "sub2;sub").
    std::sort(dirs.begin(), dirs.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    return dirs;
}

std::string ModuleManager::path_variable() const {
    return m_path_variable_provider ? m_path_variable_provider() : std::string{};
}

void ModuleManager::set_default_dll_directories(u32 flags) {
    m_default_dll_directory_flags = flags;
}

u64 ModuleManager::add_dll_directory(std::string directory) {
    if (directory.empty()) {
        return 0;
    }
    std::unique_lock<HostRwLock> tables(m_tables_mutex);
    const u64 cookie = m_next_dll_directory_cookie++;
    m_user_dll_directories.emplace(cookie, std::move(directory));
    return cookie;
}

bool ModuleManager::remove_dll_directory(u64 cookie) {
    std::unique_lock<HostRwLock> tables(m_tables_mutex);
    return m_user_dll_directories.erase(cookie) != 0;
}

} // namespace vitreo::winapi::ntdll
