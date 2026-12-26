// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// CLI-002: main-image TLS directory and the primary thread TLS array

#include "run_internal.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "core/pe/mapper/section_mapper.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include <vitreo/diagnostics.hpp>

#include <limits>

namespace vitreo::cli {

namespace {

// The primary thread's TEB.ThreadLocalStoragePointer exists whether or not
// the EXE has an IMAGE_TLS_DIRECTORY: teb_setup.cpp seeds the field with 0,
// and a DLL loaded later that DOES have static TLS reads a null array from
// gs:[0x58] on the MAIN thread and faults at `mov reg,[rcx+rdx*8]` with
// rcx = 0.
//
// Measured: a browser helper executable has no TLS directory but its
// loaded library does, so the first UI navigation took an access
// violation reading 0x8 and killed the renderer.
// Worker threads already allocate this unconditionally -- see the "Always
// allocate a per-thread TLS array" path in guest_thread_context.cpp. This
// gives the main thread the same guarantee. The loader owns the vector from
// here on and grows it when an index passes its end.
std::optional<RunResult> publish_main_thread_tls_array(
    GuestMemory& memory, winapi::ModuleManager& modules,
    const pe::ParsedPe& pe, const pe::TebInfo& teb_info) {
    const u64 tls_ptr_field =
        teb_info.teb_address + (pe.is_64bit ? 0x58u : 0x2Cu);
    const u32 slot_bytes = pe.is_64bit ? 8u : 4u;
    const u64 array_bytes = round_up_host_page(
        static_cast<u64>(modules.tls_array_capacity()) * slot_bytes);
    const u64 array_addr = memory.find_free_gap(
        memory.placement_floor(teb_info.peb_address + 0x2000),
        static_cast<usize>(array_bytes),
        kLinearHostPageSize);
    if (array_addr == 0 ||
        memory.map_region(array_addr, static_cast<usize>(array_bytes),
                          MemoryProtection::ReadWrite).is_err()) {
        return RunResult{1, 0, "Unable to allocate main-image TLS array",
                         false};
    }
    const bool published = pe.is_64bit
        ? memory.write_u64(tls_ptr_field, array_addr).is_ok()
        : memory.write_u32(tls_ptr_field,
                           static_cast<u32>(array_addr)).is_ok();
    if (!published) {
        return RunResult{1, 0, "Unable to publish main-image TLS", false};
    }
    const auto teb = static_cast<GuestAddr>(teb_info.teb_address);
    modules.set_main_teb(teb);
    modules.register_thread_teb(teb, pe.is_64bit ? 64u : 32u,
                                static_cast<u32>(array_bytes / slot_bytes));
    return std::nullopt;
}

/// IMAGE_TLS_DIRECTORY32 {Start 0, End 4, AddressOfIndex 8,
/// AddressOfCallBacks 12, SizeOfZeroFill 16} and IMAGE_TLS_DIRECTORY64
/// {Start 0, End 8, AddressOfIndex 16, AddressOfCallBacks 24,
/// SizeOfZeroFill 32}. A thread's block is (End - Start) + SizeOfZeroFill:
/// https://learn.microsoft.com/en-us/windows/win32/debug/pe-format#the-tls-directory
std::optional<RunResult> validate_main_tls_directory(
    GuestMemory& memory, const pe::ParsedPe& pe, u64 tls_dir_va,
    u64& pe_tls_callbacks_addr) {
    const u32 field = pe.is_64bit ? 8u : 4u;
    const auto read_field = [&](u32 index) {
        return pe.is_64bit
            ? memory.read_u64(tls_dir_va + index * field)
            : memory.read_u32(tls_dir_va + index * field).map([](u32 v) {
                  return static_cast<u64>(v);
              });
    };
    const auto raw_data_start = read_field(0);
    const auto raw_data_end = read_field(1);
    const auto index_addr = read_field(2);
    const auto callbacks_addr = read_field(3);
    const auto zero_fill = memory.read_u32(tls_dir_va + 4u * field);
    if (raw_data_start.is_err() || raw_data_end.is_err() ||
        index_addr.is_err() || callbacks_addr.is_err() ||
        zero_fill.is_err() || index_addr.value() == 0 ||
        raw_data_end.value() < raw_data_start.value()) {
        return RunResult{1, 0, "Invalid main-image TLS directory", false};
    }
    const u64 tls_data_span = raw_data_end.value() - raw_data_start.value();
    const u64 tls_total_size = tls_data_span + zero_fill.value();
    if (tls_total_size < tls_data_span ||
        tls_total_size > std::numeric_limits<u32>::max() - 0xFFFu) {
        return RunResult{1, 0, "Oversized main-image TLS", false};
    }
    pe_tls_callbacks_addr = callbacks_addr.value();
    return std::nullopt;
}

/// The EXE's static TLS goes through the same loader path as every DLL's.
/// Nothing has taken an implicit-TLS index before the primary thread's TEB is
/// registered, so the EXE's is 0.
std::optional<RunResult> setup_main_tls_slot(
    const RunConfig& config, GuestMemory& memory,
    winapi::ModuleManager& modules, const pe::ParsedPe& pe,
    const pe::MappedImage& image, const pe::TebInfo& teb_info,
    u64 tls_dir_va, const std::string& win_exe_path) {
    const auto slot = modules.setup_dll_tls(
        static_cast<GuestAddr>(image.base_address), pe.is_64bit ? 64u : 32u,
        static_cast<GuestAddr>(tls_dir_va), win_exe_path.c_str());
    if (!slot) {
        return RunResult{1, 0, "Unable to set up main-image TLS", false};
    }
    if (*slot != 0) {
        return RunResult{1, 0, "Main-image TLS index is not 0", false};
    }
    const u64 tls_ptr_field =
        teb_info.teb_address + (pe.is_64bit ? 0x58u : 0x2Cu);
    const u64 array = pe.is_64bit
        ? memory.read_u64(tls_ptr_field).value_or(0)
        : memory.read_u32(tls_ptr_field).value_or(0);
    const u64 block = array == 0 ? 0
        : pe.is_64bit ? memory.read_u64(array).value_or(0)
                      : memory.read_u32(array).value_or(0);
    if (block == 0) {
        return RunResult{1, 0, "Unable to allocate main-image TLS storage",
                         false};
    }
    if (config.verbose) {
        VITREO_TRACE("[vitreo] TLS: array=0x%llx, data=0x%llx, index 0\n",
                     static_cast<unsigned long long>(array),
                     static_cast<unsigned long long>(block));
    }
    return std::nullopt;
}

}  // namespace

std::optional<RunResult> setup_main_image_tls(
    const RunConfig& config, GuestMemory& memory,
    winapi::ModuleManager& modules, const pe::ParsedPe& pe,
    const pe::MappedImage& image, const pe::TebInfo& teb_info,
    const std::string& win_exe_path, u64& pe_tls_callbacks_addr) {
    if (auto failed =
            publish_main_thread_tls_array(memory, modules, pe, teb_info)) {
        return failed;
    }
    const auto& tls_dir = pe.data_directories[pe::DIR_TLS];
    if (tls_dir.VirtualAddress == 0 || tls_dir.Size == 0) {
        return std::nullopt;
    }
    const u64 tls_dir_va = image.base_address + tls_dir.VirtualAddress;
    if (auto failed = validate_main_tls_directory(memory, pe, tls_dir_va,
                                              pe_tls_callbacks_addr)) {
        return failed;
    }
    return setup_main_tls_slot(config, memory, modules, pe, image, teb_info,
                               tls_dir_va, win_exe_path);
}

} // namespace vitreo::cli
