/// @file file_mapping.cpp
/// @brief Implementation of memory-mapped files (WIN32-066)

#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/system/ntdll/vm/file_mapping_internal.hpp"
#include "winapi/kernel32/memory/file_mapping_exports.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/kernel32/kernel32_switches.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/host_gui_pump.hpp"
#include "capsule/vfs/vfs.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/shared_memory.hpp"

#include <algorithm>
#include <atomic>
#include "winapi/kernel32/synchronization/sync_exports.hpp"

#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Thunk Registration
// =============================================================================

namespace {

/// What the placeholder-mapping exports reach: the mapping manager and the
/// virtual memory manager. Both outlive the registry; the struct itself is
/// owned by the entries (append_rows' shared_ptr overload).
struct PlaceholderMappingCtx {
    FileMappingManager& mgr;
    VirtualMemoryManager& vmm;
};

void kernel32_CreateFileMappingW(Marshaler& m, FileMappingManager& mgr) {
    u32 h_file    = static_cast<u32>(m.arg(0));
    const GuestAddr security_attributes = m.arg_ptr(1);
    bool inheritable = false;
    if (security_attributes != 0) {
        const GuestAddr inherit_offset =
            m.cpu_is_64bit() ? 16u : 8u;
        inheritable =
            m.read_u32(security_attributes + inherit_offset)
                .value_or(0) != 0;
    }
    u32 protect   = static_cast<u32>(m.arg(2));
    u32 size_high = static_cast<u32>(m.arg(3));
    u32 size_low  = static_cast<u32>(m.arg(4));

    u64 max_size = (static_cast<u64>(size_high) << 32) | size_low;

    std::string name;
    GuestAddr name_ptr = m.arg_ptr(5);
    if (name_ptr != 0) {
        auto res = m.read_wide_string(name_ptr);
        if (res.is_ok()) {
            name = res.value();
        }
    }

    Handle result = mgr.create_file_mapping(
        static_cast<Handle>(h_file),
        protect, max_size, name, inheritable, nullptr,
        sync_security_attributes_factory(m, security_attributes));
    // Same gate as the ReadFile load-path trace: a guest that maps a
    // package instead of streaming it takes a completely different
    // path, so the two must be readable in one ordered log.
    const bool log_io = switches::kernel32::log_fileio.enabled();
    if (log_io) {
        std::fprintf(stderr,
            "[fileio] ret=0x%llx CreateFileMappingW(hfile=0x%x prot=0x%x "
            "max=%llu) -> 0x%x\n",
            static_cast<unsigned long long>(m.guest_return_address()),
            h_file, protect,
            static_cast<unsigned long long>(max_size),
            static_cast<unsigned>(result));
    }
    m.set_return(static_cast<u64>(result));
}

void kernel32_OpenFileMappingW(Marshaler& m, FileMappingManager& mgr) {
    u32 access = static_cast<u32>(m.arg(0));
    const bool inheritable = m.arg(1) != 0;

    std::string name;
    GuestAddr name_ptr = m.arg_ptr(2);
    if (name_ptr != 0) {
        auto res = m.read_wide_string(name_ptr);
        if (res.is_ok()) {
            name = res.value();
        }
    }

    Handle result =
        mgr.open_file_mapping(access, name, inheritable);
    m.set_return(static_cast<u64>(result));
}

void kernel32_MapViewOfFile(Marshaler& m, FileMappingManager& mgr) {
    u32 h_mapping = static_cast<u32>(m.arg(0));
    u32 access    = static_cast<u32>(m.arg(1));
    u32 off_high  = static_cast<u32>(m.arg(2));
    u32 off_low   = static_cast<u32>(m.arg(3));
    u64 num_bytes = m.arg(4);

    u64 offset = (static_cast<u64>(off_high) << 32) | off_low;

    GuestAddr result = mgr.map_view_of_file(
        static_cast<Handle>(h_mapping),
        access, offset, num_bytes);
    VITREO_TRACE(
        "[file_mapping] MapViewOfFile(h=0x%x, access=0x%x, "
        "off=0x%llx, bytes=%llu) -> 0x%llx\n",
        h_mapping, access,
        static_cast<unsigned long long>(offset),
        static_cast<unsigned long long>(num_bytes),
        static_cast<unsigned long long>(result));
    const bool log_io_mv = switches::kernel32::log_fileio.enabled();
    if (log_io_mv) {
        std::fprintf(stderr,
            "[fileio] ret=0x%llx MapViewOfFile(h=0x%x access=0x%x "
            "off=0x%llx bytes=%llu) -> 0x%llx\n",
            static_cast<unsigned long long>(m.guest_return_address()),
            h_mapping, access,
            static_cast<unsigned long long>(offset),
            static_cast<unsigned long long>(num_bytes),
            static_cast<unsigned long long>(result));
    }
    m.set_return(static_cast<u64>(result));
}

void kernel32_CreateFileMappingA(Marshaler& m, FileMappingManager& mgr) {
    u32 h_file    = static_cast<u32>(m.arg(0));
    const GuestAddr security_attributes = m.arg_ptr(1);
    bool inheritable = false;
    if (security_attributes != 0) {
        const GuestAddr inherit_offset =
            m.cpu_is_64bit() ? 16u : 8u;
        inheritable =
            m.read_u32(security_attributes + inherit_offset)
                .value_or(0) != 0;
    }
    u32 protect   = static_cast<u32>(m.arg(2));
    u32 size_high = static_cast<u32>(m.arg(3));
    u32 size_low  = static_cast<u32>(m.arg(4));

    u64 max_size = (static_cast<u64>(size_high) << 32) | size_low;

    std::string name;
    GuestAddr name_ptr = m.arg_ptr(5);
    if (name_ptr != 0) {
        auto res = m.read_ansi_string(name_ptr);
        if (res.is_ok()) {
            name = res.value();
        }
    }

    Handle result = mgr.create_file_mapping(
        static_cast<Handle>(h_file),
        protect, max_size, name, inheritable, nullptr,
        sync_security_attributes_factory(m, security_attributes));
    // TS3.exe imports the ANSI variant, so this is the one that
    // decides whether the guest maps its packages or falls back to
    // streaming them through ReadFile.
    const bool log_io_a = switches::kernel32::log_fileio.enabled();
    if (log_io_a) {
        std::fprintf(stderr,
            "[fileio] ret=0x%llx CreateFileMappingA(hfile=0x%x prot=0x%x "
            "max=%llu) -> 0x%x\n",
            static_cast<unsigned long long>(m.guest_return_address()),
            h_file, protect,
            static_cast<unsigned long long>(max_size),
            static_cast<unsigned>(result));
    }
    m.set_return(static_cast<u64>(result));
}

void kernel32_OpenFileMappingA(Marshaler& m, FileMappingManager& mgr) {
    u32 access = static_cast<u32>(m.arg(0));
    const bool inheritable = m.arg(1) != 0;

    std::string name;
    GuestAddr name_ptr = m.arg_ptr(2);
    if (name_ptr != 0) {
        auto res = m.read_ansi_string(name_ptr);
        if (res.is_ok()) {
            name = res.value();
        }
    }

    Handle result =
        mgr.open_file_mapping(access, name, inheritable);
    m.set_return(static_cast<u64>(result));
}

void kernel32_MapViewOfFileEx(Marshaler& m, FileMappingManager& mgr) {
    u32 h_mapping = static_cast<u32>(m.arg(0));
    u32 access    = static_cast<u32>(m.arg(1));
    u32 off_high  = static_cast<u32>(m.arg(2));
    u32 off_low   = static_cast<u32>(m.arg(3));
    u64 num_bytes = m.arg(4);
    GuestAddr base_address = m.arg_ptr(5);

    u64 offset = (static_cast<u64>(off_high) << 32) | off_low;

    GuestAddr result = mgr.map_view_of_file_ex(
        static_cast<Handle>(h_mapping), access, offset, num_bytes,
        base_address);
    VITREO_TRACE(
        "[file_mapping] MapViewOfFileEx(h=0x%x, access=0x%x, "
        "off=0x%llx, bytes=%llu, base=0x%llx) -> 0x%llx\n",
        h_mapping, access,
        static_cast<unsigned long long>(offset),
        static_cast<unsigned long long>(num_bytes),
        static_cast<unsigned long long>(base_address),
        static_cast<unsigned long long>(result));
    m.set_return(static_cast<u64>(result));
}

void kernel32_UnmapViewOfFile(Marshaler& m, FileMappingManager& mgr) {
    GuestAddr base = m.arg_ptr(0);
    bool ok = mgr.unmap_view_of_file(base);
    m.set_return(ok ? 1u : 0u);
}

void kernel32_FlushViewOfFile(Marshaler& m, FileMappingManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_NOACCESS); m.set_return(0); return; }
    GuestAddr base = m.arg_ptr(0);
    u64 num_bytes = m.arg(1);
    bool ok = mgr.flush_view_of_file(base, num_bytes);
    VITREO_TRACE("[file_mapping] FlushViewOfFile(0x%llx, 0x%llx) -> %d gle=%u\n",
                 static_cast<unsigned long long>(base),
                 static_cast<unsigned long long>(num_bytes), ok ? 1 : 0,
                 ok ? 0u : get_last_error());
    m.set_return(ok ? 1u : 0u);
}

void kernel32_MapViewOfFile3(Marshaler& m, PlaceholderMappingCtx& c) {
    const u64 process = m.arg(1);
    const bool current_process =
        process == 0 || process == ~u64{0} ||
        process == 0xFFFF'FFFFu;
    if (!current_process) {
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }

    const Handle mapping = static_cast<Handle>(m.arg(0));
    const GuestAddr base = m.arg_ptr(2);
    u64 offset = 0;
    u64 view_size = 0;
    u32 allocation_type = 0;
    u32 page_protection = 0;
    u64 extended_parameters = 0;
    u32 parameter_count = 0;
    if (m.cpu_is_64bit()) {
        offset = m.arg(3);
        view_size = m.arg(4);
        allocation_type = static_cast<u32>(m.arg(5));
        page_protection = static_cast<u32>(m.arg(6));
        extended_parameters = m.arg(7);
        parameter_count = static_cast<u32>(m.arg(8));
    } else {
        offset = m.arg(3) | (m.arg(4) << 32);
        view_size = m.arg(5);
        allocation_type = static_cast<u32>(m.arg(6));
        page_protection = static_cast<u32>(m.arg(7));
        extended_parameters = m.arg(8);
        parameter_count = static_cast<u32>(m.arg(9));
    }
    if (parameter_count != 0) {
        (void)extended_parameters;
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }

    const GuestAddr result = c.mgr.map_view_of_file3(
        mapping, base, offset, view_size, allocation_type,
        page_protection, c.vmm);
    m.set_return(result);
}

void kernel32_UnmapViewOfFile2(Marshaler& m, PlaceholderMappingCtx& c) {
    const u64 process = m.arg(0);
    const bool current_process =
        process == 0 || process == ~u64{0} ||
        process == 0xFFFF'FFFFu;
    if (!current_process) {
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }
    const bool ok = c.mgr.unmap_view_of_file2(
        m.arg_ptr(1), static_cast<u32>(m.arg(2)), c.vmm);
    m.set_return(ok ? 1u : 0u);
}

// The file mapping exports, in registration order (thunk addresses follow it).
constexpr ExportRow<FileMappingManager> kFileMappingExports[] = {
    row<FileMappingManager, kernel32_CreateFileMappingW>("CreateFileMappingW", 0, 24),
    row<FileMappingManager, kernel32_OpenFileMappingW>("OpenFileMappingW", 0, 12),
    row<FileMappingManager, kernel32_MapViewOfFile>("MapViewOfFile", 0, 20),
    // CreateFileMappingA (6 args, stdcall_bytes=24) -- ANSI name variant
    row<FileMappingManager, kernel32_CreateFileMappingA>("CreateFileMappingA", 0, 24),
    // OpenFileMappingA (3 args, stdcall_bytes=12) -- ANSI name variant
    row<FileMappingManager, kernel32_OpenFileMappingA>("OpenFileMappingA", 0, 12),
    // MapViewOfFileEx (6 args, stdcall_bytes=24) -- same as MapViewOfFile + base hint
    row<FileMappingManager, kernel32_MapViewOfFileEx>("MapViewOfFileEx", 0, 24),
    row<FileMappingManager, kernel32_UnmapViewOfFile>("UnmapViewOfFile", 0, 4),
    row<FileMappingManager, kernel32_FlushViewOfFile>("FlushViewOfFile", 0, 8),
};

// The placeholder mapping exports, in registration order.
constexpr ExportRow<PlaceholderMappingCtx> kPlaceholderMappingExports[] = {
    row<PlaceholderMappingCtx, kernel32_MapViewOfFile3>("MapViewOfFile3", 0, 40),
    row<PlaceholderMappingCtx, kernel32_UnmapViewOfFile2>("UnmapViewOfFile2", 0, 12),
};

}  // namespace

DllExports create_file_mapping_thunks(FileMappingManager& mgr) {
    DllExports exports;
    append_rows(exports, kFileMappingExports, mgr);
    return exports;
}

DllExports create_placeholder_mapping_thunks(FileMappingManager& mgr,
                                              VirtualMemoryManager& vmm) {
    DllExports exports;
    exports.entries.reserve(2);
    append_rows(exports, kPlaceholderMappingExports,
                std::make_shared<PlaceholderMappingCtx>(PlaceholderMappingCtx{mgr, vmm}));
    return exports;
}

} // namespace vitreo::winapi::kernel32
