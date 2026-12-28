// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// DLL registry part: kernelbase surface collection; kernel32.dll and ntdll.dll

#include "winapi/kernel32/process/process_snapshot.hpp"
#include "winapi/common/c_specific_handler.hpp"
#include "winapi/core/export_forwards.hpp"
#include "winapi/kernel32/kernel32_ntdll_forwarded.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "ipc/process_handle.hpp"
#include "winapi/system/ntdll/nt_event.hpp"
#include "winapi/system/ntdll/nt_query_virtual_memory.hpp"
#include "winapi/system/ntdll/nt_system_basic_info.hpp"
#include "winapi/system/ntdll/nt_system_process_information.hpp"
#include "winapi/system/ntdll/nt_object_types.hpp"
#include "ipc/thread_registry.hpp"
#include "ipc/process_registry.hpp"
#include "platform/host_hardware.hpp"
#include "winapi/system/ntdll/nt_query_attributes_file.hpp"
#include "winapi/system/ntdll/nt_read_write_virtual_memory.hpp"
#include "winapi/system/ntdll/rtl_staples.hpp"
#include "winapi/system/ntdll/ntdll_crt.hpp"
#include "dll_registry_internal.hpp"
#include "winapi/system/ntdll/rtl_bitmap.hpp"
#include "winapi/advapi32/registry/registry.hpp"
#include "winapi/system/ntdll/rtl_registry_directory.hpp"
#include "winapi/advapi32/security/security.hpp"

#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/error_exports.hpp"
#include "winapi/kernel32/text/format_message.hpp"
#include "winapi/kernel32/locale/normalization.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/kernel32/locale/string_conv_exports.hpp"
#include "winapi/kernel32/filesystem/file_exports.hpp"
#include "winapi/kernel32/path/pathcch.hpp"
#include "winapi/kernel32/kernel32_in_chain.hpp"
#include "winapi/kernel32/kernel32_export_surface.hpp"
#include "winapi/system/ntdll/ntdll_system_services.hpp"
#include "winapi/kernel32/memory/file_mapping_exports.hpp"
#include "winapi/kernel32/thread/thread_exports.hpp"
#include "winapi/kernel32/synchronization/sync_exports.hpp"
#include "winapi/kernel32/handle_exports.hpp"
#include "winapi/kernel32/module/module_exports.hpp"

#include <mutex>
#include <condition_variable>
#include <cctype>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace vitreo::cli {

/// Give KernelBase every entry of @p src (the exports of @p src_dll) that the
/// real KernelBase exports -- the same implementation, published under the
/// DLL Windows publishes it in, in @p src's order. Across DLLs the first
/// registration wins, so KernelBase's own entries come first. Within @p src
/// the LAST entry of a name is taken: that is the one
/// ThunkRegistry::register_dll binds for the source DLL (by_name is
/// last-wins), so kernel32!X and kernelbase!X are one implementation. Taking
/// the first gave KernelBase stale duplicates (Sleep with a u32 overflow,
/// a UTC-copying TzSpecificLocalTimeToSystemTime, a path-blind
/// GetDiskFreeSpaceExW). KernelBase's ordinals are its own, so the copies
/// bind by name.
void collect_kernelbase_surface(winapi::DllExports& kernelbase,
                                const winapi::DllExports& src,
                                std::string_view src_dll) {
    winapi::apply_export_forwards(kernelbase, "kernelbase.dll", src, src_dll,
                                  {.order = winapi::ForwardScan::Order::Entries,
                                   .last_only = true,
                                   .include_internal = true,
                                   .skip_present = true});
}

namespace {

/// @p path spelled with each existing component's real name: the file's own
/// name is reported, not the spelling it was opened with
/// (nt_query_virtual_memory_probe name_data_view: "...\system32\shell32.dll"
/// opened, "...\System32\shell32.dll" reported). Components that do not
/// exist keep their spelling.
std::string on_disk_case(capsule::Vfs& vfs, const std::string& path) {
    if (path.size() < 3 || path[1] != ':') return path;
    std::string out = path.substr(0, 3);
    usize start = 3;
    while (start < path.size()) {
        const usize end = path.find_first_of("\\/", start);
        const std::string component =
            path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        std::string chosen = component;
        if (auto entries = vfs.list_dir(out); entries.is_ok()) {
            for (const auto& entry : entries.value()) {
                if (entry.name.size() == component.size() &&
                    std::equal(entry.name.begin(), entry.name.end(), component.begin(),
                               [](char a, char b) {
                                   return std::tolower(static_cast<unsigned char>(a)) ==
                                          std::tolower(static_cast<unsigned char>(b));
                               })) {
                    chosen = entry.name;
                    break;
                }
            }
        }
        out += chosen;
        if (end == std::string::npos) break;
        out += '\\';
        start = end + 1;
    }
    return out;
}

/// Register the copy apply_export_forwards staged for ntdll's @p name at
/// this point of ntdll's table rather than with the remaining forwarders.
void take_forwarded(winapi::DllExports& ntdll, winapi::DllExports& staged,
                    std::string_view name) {
    auto& entries = staged.entries;
    const auto it = std::find_if(entries.begin(), entries.end(),
                                 [name](const winapi::ExportEntry& e) { return e.name == name; });
    if (it == entries.end()) {
        std::fprintf(stderr, "[vitreo] BUG register_core_dlls: no kernel32 entry forwards to ntdll!%.*s\n",
                     static_cast<int>(name.size()), name.data());
        std::fflush(stderr);
        std::abort();
    }
    ntdll.entries.push_back(std::move(*it));
    entries.erase(it);
}

}  // namespace

namespace {

void register_kernelbase_and_kernel32(RuntimeContext& ctx, winapi::DllExports& kernelbase,
                                      winapi::DllExports& forwarded_to_ntdll, bool guest_is_64bit) {
    auto& reg = ctx.thunk_registry;

    // -- kernelbase.dll (registered after the DLLs it shares code with) --
    // Modern Windows keeps the low-level implementations for this memory API
    // family in KernelBase even when the SDK import library exposes some of
    // them through Kernel32.
    {
        winapi::DllExports own;
        merge_exports(own, winapi::make_virtual_protect_exports(ctx.vmm, ctx.vqm));
        merge_exports(own, winapi::create_placeholder_mapping_thunks(
                               ctx.fmm_mgr, ctx.vmm));
        // The PathCch family is a KernelBase export in its own right; the
        // api-ms-win-core-path API set is only a forwarder to it.
        merge_exports(own, winapi::make_pathcch_exports(&ctx.gl_mgr));
        for (auto& e : own.entries) kernelbase.entries.push_back(std::move(e));
    }

    // kernel32 entries that ntdll also exports under their forwarder name.

    // -- kernel32.dll --
    {
        winapi::DllExports k32;
        merge_exports(k32, winapi::make_process_exports(ctx.process_mgr, &ctx.gl_mgr));
        merge_exports(k32, winapi::make_process_handle_exports(ctx.process_mgr, ctx.handle_table));
        merge_exports(k32, winapi::make_console_exports(ctx.console_mgr));
        merge_exports(k32, winapi::make_file_exports(ctx.file_mgr));
        merge_exports(k32, winapi::make_filepos_exports(
                               ctx.file_mgr, &ctx.ntdll_ext_mgr));
        merge_exports(k32, winapi::create_sysinfo_thunks(ctx.sysinfo_mgr));
        merge_exports(k32, winapi::create_critical_section_thunks(ctx.cs_mgr));
        merge_exports(k32, winapi::create_fiber_fls_thunks(ctx.fls_mgr));
        merge_exports(k32, winapi::create_file_mapping_thunks(ctx.fmm_mgr));
        k32.entries.push_back({"K32GetMappedFileNameW", 0,
            [&ctx](winapi::Marshaler& m) { ctx.psapi_mgr.get_mapped_file_name(m, true); }, 16});
        k32.entries.push_back({"K32GetMappedFileNameA", 0,
            [&ctx](winapi::Marshaler& m) { ctx.psapi_mgr.get_mapped_file_name(m, false); }, 16});

        merge_exports(k32, winapi::create_placeholder_mapping_thunks(
                               ctx.fmm_mgr, ctx.vmm));
        merge_exports(k32, winapi::create_file_search_thunks(ctx.fsearch_mgr));
        merge_exports(k32, winapi::create_global_local_thunks(ctx.gl_mgr));
        merge_exports(k32, winapi::make_string_conv_exports());
        merge_exports(k32, winapi::create_time_thunks(ctx.time_mgr));
        merge_exports(k32, winapi::make_module_exports(ctx.module_mgr));
        merge_exports(k32, winapi::make_environment_exports(ctx.env_mgr));
        merge_exports(k32, winapi::make_virtual_protect_exports(ctx.vmm, ctx.vqm));
        merge_exports(k32, winapi::create_heap_ext_thunks(ctx.heap_ext, ctx.heap_mgr));
        merge_exports(k32, winapi::make_tls_exports(ctx.tls_mgr));
        merge_exports(k32, winapi::create_thread_thunks(ctx.thread_mgr));
        winapi::add_threadpool_exports(k32, ctx.threadpool_mgr);
        merge_exports(k32, winapi::create_sync_thunks(ctx.sync_mgr));
        merge_exports(k32, winapi::make_handle_exports(ctx.handle_table));
        merge_exports(k32, winapi::make_error_exports());
        merge_exports(k32, winapi::format_message::make_format_message_exports(
                               ctx.k32_ext_mgr, ctx.gl_mgr, ctx.locale_str_mgr));
        merge_exports(k32, winapi::create_locale_string_thunks(ctx.locale_str_mgr));
        merge_exports(k32, winapi::create_file_ops_thunks(ctx.file_ops_mgr));
        merge_exports(k32, winapi::create_kernel32_ext_thunks(ctx.k32_ext_mgr));
        // VerLanguageNameW/A live on both version.dll and kernel32 (forwarder).
        merge_exports(k32, winapi::create_version_thunks(ctx.ver_mgr));
        // PathCch*: api-ms-win-core-path-l1-1-0.dll forwards to KernelBase on
        // Windows, and Vitreo's API-set resolver sends api-ms-win-core-* here.
        merge_exports(k32, winapi::make_pathcch_exports(&ctx.gl_mgr));
        // PssCaptureSnapshot / PssQuerySnapshot / PssFreeSnapshot.
        winapi::add_process_snapshot_exports(k32, ctx.k32_ext_mgr);
        // NormalizeString, IsNormalizedString, IdnToAscii/Unicode/
        // NameprepUnicode: kernel32 and kernelbase both export them by name.
        merge_exports(k32, winapi::nls::create_normalization_thunks());
        // L3-K: the in-chain class of the hot exports, from their contract
        // (kernel32_in_chain.cpp); before the kernelbase copies are taken.
        winapi::kernel32::apply_in_chain_classes(k32);
        // Forwarded exports no other kernel32 family owns.
        merge_exports(k32, winapi::make_kernel32_ntdll_forwarded_exports(
                               guest_is_64bit, ctx.module_mgr, ctx.k32_ext_mgr));
        winapi::add_local_unwind_export(k32, guest_is_64bit);
        winapi::apply_export_forwards(k32, "kernel32.dll", k32, "kernel32.dll", {},
                                      guest_is_64bit);
        collect_kernelbase_surface(kernelbase, k32, "kernel32.dll");
        winapi::apply_export_forwards(forwarded_to_ntdll, "ntdll.dll", k32, "kernel32.dll",
                                      {}, guest_is_64bit);
        // kernel32's Reg* exports are advapi32's entries (export_forwards.cpp).
        // Added after the kernelbase surface is taken: advapi32's registration
        // contributes these to kernelbase itself. Name-only: advapi32's
        // ordinals are not kernel32's, and kernel32's own are not recorded.
        {
            winapi::DllExports registry =
                winapi::create_advapi32_registry_thunks(ctx.reg_thunks);
            winapi::add_registry_key_security_exports(registry, ctx.sec_stubs,
                                                      ctx.reg_thunks);
            winapi::apply_export_forwards(k32, "kernel32.dll", registry, "advapi32.dll",
                                          {.order = winapi::ForwardScan::Order::Entries},
                                          guest_is_64bit);
        }
        // Appended after every kernel32 entry above (console_scroll_tape.cpp).
        merge_exports(k32, winapi::kernel32::make_console_scroll_tape_exports(
                               ctx.console_mgr, ctx.handle_table, ctx.process_mgr, ctx.k32_ext_mgr));
        // Last: kernel32 publishes exactly Windows' names. KernelBase and the
        // ntdll forwarders have already taken their copies above.
        (void)winapi::kernel32::hide_names_windows_kernel32_lacks(k32, guest_is_64bit);
        (void)reg.register_dll("kernel32.dll", std::move(k32));
    }

    // -- Normaliz.dll --
    // Windows' export table is exactly these five, ordinals 1-5 on x86 and
    // x64, each forwarding to kernelbase. Importers bind it by name
    // (libcurl's IdnToAscii) as well as LoadLibrary it.
    {
        auto normaliz = winapi::nls::create_normalization_thunks();
        for (auto& entry : normaliz.entries) {
            entry.ordinal = winapi::nls::normaliz_ordinal(entry.name);
        }
        (void)reg.register_dll("normaliz.dll", std::move(normaliz));
    }
}

void register_ntdll(RuntimeContext& ctx, winapi::DllExports& forwarded_to_ntdll,
                    bool guest_is_64bit) {
    auto& reg = ctx.thunk_registry;

    // -- ntdll.dll --
    {
        winapi::DllExports ntdll;
        merge_exports(ntdll, winapi::make_ntdll_exports(ctx.ntdll_mgr));
        merge_exports(ntdll, winapi::make_ntdll_ext_exports(ctx.ntdll_ext_mgr, guest_is_64bit));
        // The Rtl heap is kernel32's heap (HeapAlloc forwards to
        // RtlAllocateHeap); one HeapManager serves both DLLs.
        merge_exports(ntdll, winapi::create_rtl_heap_thunks(ctx.heap_ext, ctx.heap_mgr));
        merge_exports(ntdll, winapi::ntdll::make_nt_event_exports(ctx.sync_mgr, ctx.handle_table));
        // NtQueryVirtualMemory answers from the same state VirtualQuery and
        // GetMappedFileName read: the wired VirtualQueryManager, the mapped
        // view or module backing an address, and the drive -> NT device map.
        winapi::ntdll::set_query_virtual_memory_host({
            [&ctx](u64 handle) {
                using Target = winapi::ntdll::NtQueryVirtualMemoryHost::Target;
                if (handle == ~u64{0} || handle == 0xFFFFFFFFull) return Target::Current;
                if (handle > static_cast<u64>(std::numeric_limits<winapi::Handle>::max())) {
                    return Target::Invalid;
                }
                const auto* process = ctx.handle_table.get_as<ipc::ProcessObject>(
                    static_cast<winapi::Handle>(handle), winapi::HandleType::Process);
                if (process == nullptr) return Target::Invalid;
                return process->pid == static_cast<pid_t>(::getpid()) ? Target::Current
                                                                     : Target::Other;
            },
            [&ctx](u64 address, winapi::MemoryBasicInformation& info, u64 maximum) {
                return ctx.vqm.virtual_query(address, info, maximum);
            },
            [&ctx](u64 address) {
                auto path = ctx.fmm_mgr.mapped_file_path(static_cast<GuestAddr>(address));
                if (path.empty()) {
                    const auto module = ctx.module_mgr.module_image_for_address(
                        static_cast<GuestAddr>(address));
                    if (module.info) path = module.info->path;
                }
                return on_disk_case(ctx.vfs, path);
            },
            [&ctx](const std::string& path) {
                return winapi::win32_to_nt_device_path(ctx.vfs, path).value_or(std::string{});
            },
        });

        // SystemBasicInformation / SystemProcessorInformation: GetSystemInfo's
        // view for the caller's bitness, and the host's physical memory.
        winapi::ntdll::set_system_basic_facts_source([&ctx](bool is_64bit) {
            const winapi::SystemInfo info =
                winapi::process_view_system_info(ctx.sysinfo_mgr, is_64bit);
            return winapi::ntdll::NtSystemBasicFacts{
                info.page_size, info.allocation_granularity, info.min_app_address,
                info.max_app_address, info.active_processor_mask,
                info.number_of_processors,
                platform::host_hardware().memory.total_bytes / 4096u,
                info.processor_architecture, info.processor_level,
                info.processor_revision};
        });

        // The process / handle / processor classes of NtQuerySystemInformation
        // list the capsule's live guest processes, this process's threads
        // and handles, and the host's processors.
        winapi::ntdll::set_nt_system_process_host({
            [&ctx] { return ipc::list_processes(ctx.capsule_root()); },
            [&ctx] { return ctx.process_mgr.get_current_process_id(); },
            [&ctx] {
                std::vector<winapi::ntdll::NtSystemThread> out;
                for (const auto& t : ctx.thread_mgr.list_system_threads()) {
                    out.push_back({t.thread_id, t.start_address, t.creation_time, t.kernel_time,
                                   t.user_time, t.base_priority, t.suspended});
                }
                return out;
            },
            [] { return ipc::thread_registry_peers(); },
            [&ctx] {
                std::vector<winapi::ntdll::NtSystemHandle> out;
                for (const winapi::Handle value : ctx.handle_table.snapshot_handles()) {
                    const auto type = ctx.handle_table.get_type(value);
                    const std::u16string_view name = winapi::ntdll::nt_object_type_name(type);
                    if (name.empty()) continue;
                    u32 access = ctx.handle_table.get_access(value);
                    if (access == winapi::HandleAccess::All) {
                        // Full access: the type's ValidAccessMask.
                        const auto* constants = winapi::ntdll::nt_object_type_constants(name);
                        access = constants ? (u32{(*constants)[20]} | (u32{(*constants)[21]} << 8) |
                                              (u32{(*constants)[22]} << 16) | (u32{(*constants)[23]} << 24))
                                           : 0u;
                    }
                    const u32 flags = ctx.handle_table.get_flags(value);
                    const u32 attributes =
                        ((flags & winapi::HandleFlags::Inherit) ? 0x2u : 0u) |
                        ((flags & winapi::HandleFlags::ProtectFromClose) ? 0x1u : 0u);
                    out.push_back({value, std::u16string(name), access, attributes});
                }
                std::sort(out.begin(), out.end(),
                          [](const auto& a, const auto& b) { return a.value < b.value; });
                return out;
            },
            [&ctx](const std::string& path) {
                return winapi::win32_to_nt_device_path(ctx.vfs, path).value_or(std::string{});
            },
            [] { return winapi::SecurityStubs::synthetic_sid(); },
            [&ctx] {
                return winapi::process_view_system_info(ctx.sysinfo_mgr, true).number_of_processors;
            },
        });

        // SystemModuleInformation answers by the caller's integrity level.
        winapi::ntdll::set_caller_integrity_source([&ctx]() -> u32 {
            bool impersonating = false;
            return ctx.sec_stubs.effective_identity(impersonating).integrity_rid;
        });

        // NtQueryAttributesFile / NtQueryFullAttributesFile answer from the
        // state GetFileAttributesEx reads, the path a file or directory
        // handle was opened on, and the drive -> NT device map.
        winapi::ntdll::set_query_attributes_file_host({
            [&ctx](const std::string& path)
                -> std::optional<winapi::ntdll::NtFileAttributes> {
                winapi::FindData data{};
                if (!ctx.fsearch_mgr.get_file_attributes_ex(path, data)) {
                    return std::nullopt;
                }
                return winapi::ntdll::NtFileAttributes{
                    data.attributes, data.creation_time, data.last_access_time,
                    data.last_write_time, data.file_size};
            },
            [&ctx](u64 handle) {
                if (handle > static_cast<u64>(std::numeric_limits<winapi::Handle>::max())) {
                    return std::string{};
                }
                return ctx.file_mgr.path_for_handle(static_cast<winapi::Handle>(handle));
            },
            [&ctx](const std::string& device_path) -> std::optional<std::string> {
                for (char letter = 'A'; letter <= 'Z'; ++letter) {
                    const auto device = winapi::nt_device_for_drive(ctx.vfs, letter);
                    if (!device || device_path.size() < device->size()) continue;
                    bool same = true;
                    for (usize i = 0; i < device->size() && same; ++i) {
                        same = std::tolower(static_cast<unsigned char>(device_path[i])) ==
                               std::tolower(static_cast<unsigned char>((*device)[i]));
                    }
                    if (!same || (device_path.size() > device->size() &&
                                  device_path[device->size()] != '\\')) {
                        continue;
                    }
                    return std::string(1, letter) + ":" + device_path.substr(device->size());
                }
                return std::nullopt;
            },
            [&ctx](char letter) {
                return winapi::nt_device_for_drive(
                           ctx.vfs, static_cast<char>(std::toupper(
                                        static_cast<unsigned char>(letter))))
                    .has_value();
            },
        });

        // NtReadVirtualMemory / NtWriteVirtualMemory: the current process
        // is copied in place; another process goes through the body of
        // ReadProcessMemory / WriteProcessMemory, which take the same five
        // arguments, and the Win32 error it reports is mapped back to the
        // status it stands for (the services do not touch the last error).
        winapi::ntdll::set_virtual_memory_copy_host({
            [&ctx](u64 handle, bool write) {
                using Target = winapi::ntdll::NtVirtualMemoryCopyHost::Target;
                constexpr u32 kProcessVmRead = 0x0010;
                constexpr u32 kProcessVmWrite = 0x0020;
                if (handle == ~u64{0} || handle == 0xFFFFFFFFull) return Target::Current;
                if (handle > static_cast<u64>(std::numeric_limits<winapi::Handle>::max())) {
                    return Target::Invalid;
                }
                const auto h = static_cast<winapi::Handle>(handle);
                if (ctx.handle_table.get(h) == nullptr) return Target::Invalid;
                const auto* process = ctx.handle_table.get_as<ipc::ProcessObject>(
                    h, winapi::HandleType::Process);
                if (process == nullptr) return Target::WrongType;
                const u32 access = ctx.handle_table.get_access(h);
                if (access != winapi::HandleAccess::All &&
                    (access & (write ? kProcessVmWrite : kProcessVmRead)) == 0) {
                    return Target::AccessDenied;
                }
                return process->pid == static_cast<pid_t>(::getpid()) ? Target::Current
                                                                     : Target::Other;
            },
            [&ctx](u64 address, winapi::MemoryBasicInformation& info, u64 maximum) {
                return ctx.vqm.virtual_query(address, info, maximum);
            },
            [&ctx](winapi::Marshaler& m, bool write) -> u32 {
                const u32 saved_error = winapi::get_last_error();
                if (write) {
                    ctx.k32_ext_mgr.impl_WriteProcessMemory(m);
                } else {
                    ctx.k32_ext_mgr.impl_ReadProcessMemory(m);
                }
                const bool ok = m.return_value() != 0;
                const u32 error = winapi::get_last_error();
                winapi::set_last_error(saved_error);
                if (ok) return 0x00000000u;                  // STATUS_SUCCESS
                switch (error) {
                case 5: return 0xC0000022u;                  // ERROR_ACCESS_DENIED
                case 6: return 0xC0000008u;                  // ERROR_INVALID_HANDLE
                case 998: return 0xC0000005u;                // ERROR_NOACCESS
                default: return 0x8000000Du;                 // ERROR_PARTIAL_COPY
                }
            },
        });
        merge_exports(ntdll, winapi::ntdll::make_nt_virtual_memory_copy_exports());
        // Last-error / QPC accessors, generic tables, ALPC attributes, the
        // fast activation frames, the query debug buffer, DOS->NT paths
        // (rtl_staples.hpp). The activation frames share kernel32's ActCtx
        // stack; DOS paths resolve against its current directory.
        merge_exports(ntdll, winapi::ntdll::make_rtl_staples_exports(
            ctx.ntdll_ext_mgr,
            winapi::ntdll::RtlStaplesServices{
                [&ctx] { return ctx.k32_ext_mgr.current_directory(); },
                [&ctx] { return ctx.sysinfo_mgr.query_performance_counter(); },
                [&ctx](u32 handle) { return ctx.k32_ext_mgr.push_loader_activation_context(handle); },
                [&ctx](u32 cookie) { ctx.k32_ext_mgr.pop_loader_activation_context(cookie); },
                [&ctx] { return ctx.k32_ext_mgr.capture_current_activation_context(); },
                [&ctx](u32 handle) { ctx.k32_ext_mgr.release_loader_activation_context(handle); },
            }));

        // x64 ntdll exports the SEH scope-table handler (dumpbin /exports
        // System32\ntdll.dll: ordinal 2346); the x86 one does not
        // (SysWOW64\ntdll.dll). EasyAntiCheat looks it up by name.
        if (guest_is_64bit) {
            ntdll.entries.push_back(winapi::make_c_specific_handler_export());
        }
        merge_exports(ntdll, winapi::make_nt_process_handle_exports(
                                 ctx.process_mgr, ctx.handle_table));
        // RTL bitmaps (winapi/system/ntdll/rtl_bitmap.hpp).
        merge_exports(ntdll, winapi::rtl_bitmap::make_exports(guest_is_64bit));
        ntdll.entries.push_back({"RtlRunOnceExecuteOnce", 0,
            [&ctx](winapi::Marshaler& m) { ctx.k32_ext_mgr.impl_RtlRunOnceExecuteOnce(m); }, 16});
        // NTSTATUS NtOpenKey(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES)
        // NTSTATUS NtOpenKeyEx(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, ULONG)
        // We don't implement a registry -- fail with STATUS_OBJECT_NAME_NOT_FOUND
        // (0xC0000034) so callers fall back to defaults.
        ntdll.entries.push_back({"NtOpenKey", 0,
            [](winapi::Marshaler& m){
                GuestAddr h = m.arg_ptr(0); (void)m.arg(1); (void)m.arg_ptr(2);
                if (h) (void)m.write_u32(h, 0);
                m.set_return(0xC0000034u);
            }, 12});
        ntdll.entries.push_back({"NtOpenKeyEx", 0,
            [](winapi::Marshaler& m){
                GuestAddr h = m.arg_ptr(0); (void)m.arg(1); (void)m.arg_ptr(2); (void)m.arg(3);
                if (h) (void)m.write_u32(h, 0);
                m.set_return(0xC0000034u);
            }, 16});
        // NTSTATUS NtQueryValueKey(HANDLE, PUNICODE_STRING ValueName,
        //                          KEY_VALUE_INFORMATION_CLASS, PVOID Buffer,
        //                          ULONG Length, PULONG ResultLength)
        // Return STATUS_OBJECT_NAME_NOT_FOUND with ResultLength = 0.
        ntdll.entries.push_back({"NtQueryValueKey", 0,
            [](winapi::Marshaler& m){
                (void)m.arg(0); (void)m.arg_ptr(1); (void)m.arg(2);
                (void)m.arg_ptr(3); (void)m.arg(4);
                GuestAddr rl = m.arg_ptr(5);
                if (rl) (void)m.write_u32(rl, 0);
                m.set_return(0xC0000034u);
            }, 24});
        // Kernel32's public vectored-exception APIs forward to these native
        // Rtl entry points in ntdll: kernel32's entries, registered here, so
        // callers that resolve ntdll exports directly observe the same
        // registrations and handles.
        take_forwarded(ntdll, forwarded_to_ntdll, "RtlAddVectoredExceptionHandler");
        take_forwarded(ntdll, forwarded_to_ntdll, "RtlRemoveVectoredExceptionHandler");
        // ntdll's own C runtime (ntdll_crt.hpp): every CRT export of the
        // guest's ntdll.dll, measured by tests/winapi/ntdll/oracle.
        winapi::ntdll_crt::add_ntdll_crt_exports(ntdll, guest_is_64bit, {
            [&ctx](GuestAddr function, const u64* args, usize count) -> u64 {
                return ctx.crt_mem_mgr.call_guest(function, args, count);
            }});
        // Forwarder targets ntdll does not implement itself.
        {
            std::unordered_set<std::string> present;
            for (const auto& entry : ntdll.entries) present.insert(entry.name);
            for (auto& entry : forwarded_to_ntdll.entries) {
                if (present.insert(entry.name).second) ntdll.entries.push_back(std::move(entry));
            }
        }
        // NtQuerySystemTime(PLARGE_INTEGER) (winternl.h). On Windows the
        // Nt/Zw export is not a SYSCALL stub but a jump into
        // RtlQuerySystemTime, which stores the system time without probing:
        // an unwritable pointer faults in the caller like any store. It
        // still holds service slot 0x5A, so it is published as a service.
        ntdll.entries.push_back({"NtQuerySystemTime", 0,
            [&sys = ctx.sysinfo_mgr](winapi::Marshaler& m) {
                const GuestAddr out = m.arg_ptr(0);
                if (m.memory().write_u64(out, sys.get_system_time_as_filetime()).is_err()) {
                    (void)m.raise_access_violation(true, out);
                    return;
                }
                m.set_return(0);
            }, 4});
        // NtNotifyChangeKey / NtNotifyChangeMultipleKeys (Learn
        // ZwNotifyChangeKey, ZwNotifyChangeMultipleKeys; measured,
        // tools/oracle_probe/nt_notify_key_probe.c): STATUS_PENDING with the
        // IO_STATUS_BLOCK set to it; on a change the block gets
        // STATUS_NOTIFY_ENUM_DIR / 0, the event is set and the APC
        // (ApcContext, IoStatusBlock, 0) is queued to the calling thread;
        // closing the key completes the same way with STATUS_NOTIFY_CLEANUP.
        // Buffer / BufferSize are ignored. Count must be 0 (Vitreo has no
        // NT-path key opening for a subordinate key: Count 1 with objects
        // fails loudly; NULL objects are STATUS_INVALID_PARAMETER on x64 and
        // STATUS_ACCESS_VIOLATION on x86, as measured).
        for (const bool multiple : {true, false}) {
            ntdll.entries.push_back({multiple ? "NtNotifyChangeMultipleKeys" : "NtNotifyChangeKey", 0,
                [&ctx, multiple](winapi::Marshaler& m) {
                    const bool x64 = m.cpu_is_64bit();
                    usize a = 0;
                    const u64 key = m.arg(a++);
                    u32 count = 0;
                    GuestAddr objects = 0;
                    if (multiple) {
                        count = m.arg32(a++);
                        objects = m.arg_ptr(a++);
                    }
                    const winapi::Handle event = static_cast<winapi::Handle>(m.arg(a++));
                    const GuestAddr apc = m.arg_ptr(a++);
                    const u64 apc_context = m.arg_ptr(a++);
                    const GuestAddr iosb = m.arg_ptr(a++);
                    const u32 filter = m.arg32(a++);
                    const bool subtree = (m.arg32(a++) & 0xFF) != 0;
                    (void)m.arg_ptr(a++);  // Buffer (ignored)
                    (void)m.arg32(a++);    // BufferSize
                    const bool asynchronous = (m.arg32(a++) & 0xFF) != 0;
                    if (count > 1 || (count == 1 && objects == 0)) {
                        m.set_return(count == 1 && !x64 ? 0xC0000005u : 0xC000000Du);
                        return;
                    }
                    if (count == 1) {
                        static std::once_flag once;
                        std::call_once(once, [] {
                            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!NtNotifyChangeMultipleKeys: "
                                                 "a subordinate key (Count 1)\n");
                        });
                        m.set_return(0xC0000002u);  // STATUS_NOT_IMPLEMENTED
                        return;
                    }
                    GuestMemory* memory = &m.memory();
                    const u32 tid = ctx.thread_mgr.get_current_thread_id();
                    struct Done {
                        std::mutex mutex;
                        std::condition_variable cv;
                        bool done = false;
                        u32 status = 0;
                    };
                    auto done = std::make_shared<Done>();
                    auto complete = [&ctx, memory, x64, event, apc, apc_context, iosb, tid, done](u32 status) {
                        if (iosb != 0) {
                            (void)memory->write_u32(iosb, status);
                            if (x64) (void)memory->write_u32(iosb + 4, 0);
                            if (x64) (void)memory->write_u64(iosb + 8, 0);
                            else (void)memory->write_u32(iosb + 4, 0);
                        }
                        if (event != 0) (void)ctx.sync_mgr.set_event(event);
                        if (apc != 0) (void)ctx.thread_mgr.queue_apc3_for_thread(tid, apc, apc_context, iosb, 0);
                        {
                            std::lock_guard lock(done->mutex);
                            done->done = true;
                            done->status = status;
                        }
                        done->cv.notify_all();
                    };
                    if (event != 0) (void)ctx.sync_mgr.reset_event(event);
                    if (iosb != 0) {
                        // Status STATUS_PENDING, Information 0 (measured).
                        (void)m.write_u32(iosb, 0x00000103u);
                        if (x64) (void)m.write_u32(iosb + 4, 0);
                        if (x64) (void)m.write_u64(iosb + 8, 0);
                        else (void)m.write_u32(iosb + 4, 0);
                    }
                    const u32 status = ctx.reg_thunks.nt_register_key_watch(key, subtree, filter, complete);
                    if (status != 0) {
                        m.set_return(status);
                        return;
                    }
                    if (asynchronous) {
                        m.set_return(0x00000103u);  // STATUS_PENDING
                        return;
                    }
                    std::unique_lock lock(done->mutex);
                    done->cv.wait(lock, [&] { return done->done; });
                    m.set_return(done->status);
                }, static_cast<u16>(multiple ? 48 : 40)});
        }
        // RtlQueryRegistryValues(Ex), RtlCheckRegistryKey, RtlSetCurrentDirectory_U,
        // RtlGet/SetCurrentTransaction (rtl_registry_directory.cpp).
        winapi::ntdll::append_rtl_registry_directory_exports(ctx.ntdll_ext_mgr, ntdll, {
            [&ctx](u64 root, const std::wstring& subkey, u64& key) {
                return ctx.reg_thunks.reg_open_key_w(root, subkey, &key);
            },
            [&ctx](u64 key) { return ctx.reg_thunks.reg_close_key(key); },
            [&ctx](u64 key, const std::wstring& name, u32& type, std::vector<u8>& data,
                   u32& size, bool expand) {
                // RRF_RT_ANY, and RRF_NOEXPAND unless expanding.
                const u32 flags = 0x0000FFFFu | (expand ? 0u : 0x10000000u);
                u32 bytes = 0;
                u32 rc = ctx.reg_thunks.reg_get_value_w(key, L"", name, flags, &type, nullptr, &bytes);
                if (rc != 0 && rc != 234u /*ERROR_MORE_DATA*/) return rc;
                data.resize(bytes);
                rc = ctx.reg_thunks.reg_get_value_w(key, L"", name, flags, &type,
                                                    bytes != 0 ? data.data() : nullptr, &bytes);
                data.resize(bytes);
                size = bytes;
                return rc;
            },
            [&ctx](u64 key, const std::wstring& name) {
                return ctx.reg_thunks.reg_delete_value_w(key, name);
            },
            [&ctx](const std::string& path) {
                const u32 saved = winapi::get_last_error();
                const bool ok = ctx.k32_ext_mgr.change_current_directory(path);
                const u32 error = ok ? 0u : winapi::get_last_error();
                winapi::set_last_error(saved);
                return error;
            },
        });
        winapi::add_unimplemented_ntdll_services(ntdll);
        winapi::add_ntdll_service_twins(ntdll);
        (void)reg.register_dll("ntdll.dll", std::move(ntdll));
        // int _fltused: a data export of both ntdll.dll builds; measured 0.
        if (const GuestAddr fltused = static_cast<GuestAddr>(ctx.vmm.virtual_alloc(
                0, 4, 0x3000 /*MEM_COMMIT|MEM_RESERVE*/, 0x04 /*PAGE_READWRITE*/));
            fltused != 0) {
            ctx.thunk_registry.register_data_export("ntdll.dll", "_fltused", fltused);
        }
    }
}

} // namespace

void register_core_dlls(RuntimeContext& ctx, winapi::DllExports& kernelbase,
                        bool guest_is_64bit) {
    winapi::DllExports forwarded_to_ntdll;
    register_kernelbase_and_kernel32(ctx, kernelbase, forwarded_to_ntdll, guest_is_64bit);
    register_ntdll(ctx, forwarded_to_ntdll, guest_is_64bit);
}

} // namespace vitreo::cli
