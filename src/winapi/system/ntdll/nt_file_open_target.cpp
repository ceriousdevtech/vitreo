// SPDX-License-Identifier: LGPL-2.1-only

/// @file nt_file_open_target.cpp
/// @brief ObjectAttributes and output rules shared by NtCreateFile and NtOpenFile.
///
/// Measured, x64 and WoW64, by tools/oracle_probe/nt_create_file_oa_probe
/// (Windows 10.0.26200); both services answer every case alike:
///  * a NULL structure or a Length that is not its size is
///    STATUS_INVALID_PARAMETER; an unreadable structure, UNICODE_STRING or
///    name buffer STATUS_ACCESS_VIOLATION; an x64 structure that is not
///    8-byte aligned STATUS_DATATYPE_MISALIGNMENT (WoW64 accepts it);
///  * Attributes may hold only OBJ_INHERIT, OBJ_CASE_INSENSITIVE, OBJ_OPENIF
///    and 0x200, 0x400, 0x800, 0x1000, 0x10000 (the attr_bit_NN sweep);
///  * without a RootDirectory a NULL or empty name is
///    STATUS_OBJECT_PATH_SYNTAX_BAD; an odd Length STATUS_OBJECT_NAME_INVALID
///    (x64 checks it before reading Buffer, WoW64 after); Length above
///    MaximumLength is accepted;
///  * a RootDirectory that is not a handle is STATUS_INVALID_HANDLE, one that
///    is not a file STATUS_OBJECT_TYPE_MISMATCH, a file that is not a
///    directory STATUS_OBJECT_PATH_NOT_FOUND; with a root, a name starting
///    with '\' is STATUS_INVALID_PARAMETER, a NULL name
///    STATUS_OBJECT_NAME_INVALID, and an empty name the directory itself;
///  * on any failure x64 writes neither *FileHandle nor the IO_STATUS_BLOCK;
///    WoW64 writes NULL to *FileHandle unless its own capture of the
///    structure, UNICODE_STRING and buffer faulted or the Length was wrong.

#include "winapi/system/ntdll/nt_file_open_target.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/nt_status.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/object/object_attributes.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/win32_namespace_path.hpp"

#include <atomic>
#include <cstdio>
#include <limits>

namespace vitreo::winapi::inline ntdll {

namespace {

constexpr u32 kStatusObjectPathSyntaxBad = 0xC000003Bu;
constexpr u32 kFileValidAttributes = 0x00011EC2u;

std::string utf8_name(const std::u16string& name) {
    if (name.empty()) return {};
    return utf16_to_utf8(reinterpret_cast<const u16*>(name.data()),
                         static_cast<int>(name.size()));
}

/// The VFS path of an NT object name: "\??\C:\x" and "\\?\C:\x" are "C:\x";
/// "\Device\<volume>\x" is "C:\x".
std::string vfs_path_for(std::string name) {
    std::string_view view = name;
    if (capsule::split_volume_guid_path(view)) return name;
    if (view.starts_with("\\??\\") || view.starts_with("\\\\?\\")) {
        return std::string(view.substr(4));
    }
    if (view.starts_with("\\Device\\")) {
        const auto pos = view.find('\\', 8);
        if (pos != std::string_view::npos) return "C:" + std::string(view.substr(pos));
    }
    return name;
}

/// The directory a RootDirectory handle names, as a VFS path.
u32 root_directory_path(NtdllExtManager& mgr, u64 root, std::string& base) {
    const HandleTable* handles = mgr.handle_table();
    if (handles == nullptr || root > std::numeric_limits<Handle>::max()) {
        return nt_status::STATUS_INVALID_HANDLE;
    }
    const auto handle = static_cast<Handle>(root);
    const HandleType type = handles->get_type(handle);
    if (type == HandleType::Invalid) return nt_status::STATUS_INVALID_HANDLE;
    if (type != HandleType::File) return nt_status::STATUS_OBJECT_TYPE_MISMATCH;
    base = mgr.nt_path_for_handle(handle);
    if (base.empty() && mgr.file_manager() != nullptr) {
        base = mgr.file_manager()->path_for_handle(handle);
    }
    if (base.empty() || mgr.vfs() == nullptr) {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true)) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!NtCreateFile: RootDirectory "
                                 "file handle with no file-system path\n");
        }
        return nt_status::STATUS_NOT_IMPLEMENTED;
    }
    const auto info = mgr.vfs()->stat(base);
    if (info.is_err() ||
        !capsule::has_attribute(info.value().attributes, capsule::FileAttributes::Directory)) {
        return nt_status::STATUS_OBJECT_PATH_NOT_FOUND;
    }
    while (base.size() > 3 && base.back() == '\\') base.pop_back();
    return nt_status::STATUS_SUCCESS;
}

/// The WoW64 thunk's copy of the structure and name, before the service runs.
/// @p name_status receives the service's own verdict on the name.
u32 wow64_capture(const Marshaler& m, GuestAddr oa, ObjectAttributes& attributes,
                  std::u16string& name, u32& name_status) {
    if (oa == 0) return nt_status::STATUS_SUCCESS;
    const ObjectAttributesPolicy capture{};
    if (const u32 st = read_object_attributes(m, oa, capture, attributes); st != 0) return st;
    if (attributes.object_name == 0) return nt_status::STATUS_SUCCESS;
    name_status = read_object_name(m, attributes.object_name, capture.fault_status,
                                   /*buffer_first=*/true, name);
    return name_status == nt_status::STATUS_OBJECT_NAME_INVALID ? nt_status::STATUS_SUCCESS
                                                                : name_status;
}

u32 read_attributes_and_name(Marshaler& m, GuestAddr handle_out, GuestAddr oa,
                             ObjectAttributes& attributes, std::u16string& name) {
    if (!m.cpu_is_64bit()) {
        u32 name_status = nt_status::STATUS_SUCCESS;
        if (const u32 st = wow64_capture(m, oa, attributes, name, name_status); st != 0) return st;
        (void)m.write_ptr(handle_out, 0);
        if (oa == 0) return nt_status::STATUS_INVALID_PARAMETER;
        if ((attributes.attributes & ~kFileValidAttributes) != 0) {
            return nt_status::STATUS_INVALID_PARAMETER;
        }
        return name_status;
    }
    if (oa == 0) return nt_status::STATUS_INVALID_PARAMETER;
    const ObjectAttributesPolicy native{.valid_attributes = kFileValidAttributes,
                                        .check_alignment = true};
    if (const u32 st = read_object_attributes(m, oa, native, attributes); st != 0) return st;
    if (attributes.object_name == 0) return nt_status::STATUS_SUCCESS;
    return read_object_name(m, attributes.object_name, native.fault_status,
                            /*buffer_first=*/false, name);
}

}  // namespace

u32 read_file_open_target(Marshaler& m, NtdllExtManager& mgr, GuestAddr handle_out,
                          GuestAddr oa, std::string& path) {
    ObjectAttributes attributes;
    std::u16string name;
    if (const u32 st = read_attributes_and_name(m, handle_out, oa, attributes, name); st != 0) {
        return st;
    }
    if (attributes.root == 0) {
        if (name.empty()) return kStatusObjectPathSyntaxBad;
        path = vfs_path_for(utf8_name(name));
        return nt_status::STATUS_SUCCESS;
    }
    std::string base;
    if (const u32 st = root_directory_path(mgr, attributes.root, base); st != 0) return st;
    if (attributes.object_name == 0) return nt_status::STATUS_OBJECT_NAME_INVALID;
    if (!name.empty() && name.front() == u'\\') return nt_status::STATUS_INVALID_PARAMETER;
    path = std::move(base);
    if (!name.empty()) {
        if (path.back() != '\\') path.push_back('\\');
        path += utf8_name(name);
    }
    return nt_status::STATUS_SUCCESS;
}

void complete_file_open(Marshaler& m, GuestAddr handle_out, GuestAddr io_status,
                        const NtdllExtManager::CreateFileResult& result) {
    const bool failed = (result.status & 0x80000000u) != 0;
    if (failed) {
        if (!m.cpu_is_64bit()) (void)m.write_ptr(handle_out, 0);
        return;
    }
    (void)m.write_ptr(handle_out, result.handle);
    if (io_status != 0) {
        (void)m.write_u32(io_status, result.status);
        (void)m.write_ptr(io_status + (m.cpu_is_64bit() ? 8u : 4u), result.information);
    }
}

}  // namespace vitreo::winapi::inline ntdll
