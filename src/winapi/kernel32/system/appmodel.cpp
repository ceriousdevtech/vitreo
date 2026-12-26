// SPDX-License-Identifier: LGPL-2.1-only

/// @file appmodel.cpp
/// @brief Package identity and AppPolicy queries (appmodel.h).
///
/// GetCurrentPackageId / GetCurrentPackageFullName and the other package
/// queries, which answer as an unpackaged desktop process does, the package
/// family-name parsers, and AppPolicyGetProcessTerminationMethod /
/// AppPolicyGetThreadInitializationType.

#include "winapi/kernel32/kernel32_ext.hpp"
#include "vitreo/filetime.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/sync/srw_word.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include <vitreo/diagnostics.hpp>
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/core/marshaler.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/process_handle.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "ipc/process_session.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "core/pe/parser/manifest_info.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "platform/macos/elevation_authorization.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/filesystem.hpp"
#include "capsule/vfs/win_path.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <sys/sysctl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <libproc.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

void Kernel32ExtManager::impl_GetCurrentPackageId(Marshaler& m) {
    // LONG GetCurrentPackageId(UINT32* bufferLength, BYTE* buffer)
    // Non-packaged desktop apps return APPMODEL_ERROR_NO_PACKAGE (15700).
    (void)m.arg(0);
    (void)m.arg(1);
    m.set_return(15700u);
}

void Kernel32ExtManager::impl_GetCurrentPackageFullName(Marshaler& m) {
    // LONG GetCurrentPackageFullName(UINT32* packageFullNameLength,
    //                                PWSTR packageFullName)
    // Vitreo does not model MSIX/AppX process identity. Every process is an
    // unpackaged desktop process, for which Learn specifies
    // APPMODEL_ERROR_NO_PACKAGE. The length and optional output buffer are not
    // package data and must not be fabricated on that failure path.
    constexpr u32 APPMODEL_ERROR_NO_PACKAGE = 15700;
    const GuestAddr length = m.arg_ptr(0);
    (void)m.arg_ptr(1);
    if (length == 0 || m_memory.read_u32(length).is_err()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    ipc::ipc_log("GetCurrentPackageFullName -> APPMODEL_ERROR_NO_PACKAGE");
    m.set_return(APPMODEL_ERROR_NO_PACKAGE);
}

void Kernel32ExtManager::impl_GetPackageFamilyName(Marshaler& m) {
    // LONG GetPackageFamilyName(HANDLE, UINT32* length, PWSTR name)
    // Learn appmodel.h: unpackaged process → APPMODEL_ERROR_NO_PACKAGE.
    constexpr u32 APPMODEL_ERROR_NO_PACKAGE = 15700;
    (void)m.arg(0);
    const GuestAddr length = m.arg_ptr(1);
    (void)m.arg_ptr(2);
    if (length == 0 || m_memory.read_u32(length).is_err()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    m.set_return(APPMODEL_ERROR_NO_PACKAGE);
}

void Kernel32ExtManager::impl_GetPackagePathByFullName(Marshaler& m) {
    // LONG GetPackagePathByFullName(PCWSTR packageFullName, UINT32* pathLength,
    //                               PWSTR path)
    // Learn (appmodel.h): succeeds with ERROR_SUCCESS when the named package
    // exists. Vitreo has no AppX package store, so any well-formed name is
    // absent → ERROR_NOT_FOUND (no fabricated install path).
    const GuestAddr name_ptr = m.arg_ptr(0);
    const GuestAddr length_ptr = m.arg_ptr(1);
    (void)m.arg_ptr(2);
    if (name_ptr == 0 || length_ptr == 0) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    if (m_memory.read_u32(length_ptr).is_err()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    const auto name = m.read_wide_string(name_ptr, 512);
    if (name.is_err() || name.value().empty()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    ipc::ipc_log("GetPackagePathByFullName name='%s' -> ERROR_NOT_FOUND",
                 name.value().c_str());
    m.set_return(error_codes::ERROR_NOT_FOUND);
}


void Kernel32ExtManager::impl_GetPackagesByPackageFamily(Marshaler& m) {
    // LONG GetPackagesByPackageFamily(PCWSTR family, UINT32* count,
    //   PWSTR* fullNames, UINT32* bufferLength, WCHAR* buffer)
    // The capsule has no AppX package repository. A valid family therefore
    // has an empty result set for the current user. Preserve the documented
    // two-call output shape by returning zero required entries/characters.
    const GuestAddr family_ptr = m.arg_ptr(0);
    const GuestAddr count_ptr = m.arg_ptr(1);
    (void)m.arg_ptr(2);
    const GuestAddr length_ptr = m.arg_ptr(3);
    (void)m.arg_ptr(4);
    if (family_ptr == 0 || count_ptr == 0 || length_ptr == 0) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    const auto family = m.read_wide_string(family_ptr, 256);
    if (family.is_err() || family.value().empty()) {
        m.set_return(error_codes::ERROR_INVALID_NAME);
        return;
    }
    if (m.write_u32(count_ptr, 0).is_err() ||
        m.write_u32(length_ptr, 0).is_err()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    ipc::ipc_log("GetPackagesByPackageFamily family='%s' -> count=0",
                 family.value().c_str());
    m.set_return(error_codes::ERROR_SUCCESS);
}

void Kernel32ExtManager::impl_PackageFamilyNameFromId(Marshaler& m) {
    // LONG PackageFamilyNameFromId(const PACKAGE_ID* id, UINT32* length,
    //                              PWSTR familyName)
    const GuestAddr package_id = m.arg_ptr(0);
    const GuestAddr length_ptr = m.arg_ptr(1);
    const GuestAddr output = m.arg_ptr(2);
    if (package_id == 0 || length_ptr == 0) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }

    // PACKAGE_ID keeps `name` at offset 16 in both ABIs. `publisherId` is the
    // fourth pointer: offset 28 in PE32 and 40 in PE32+.
    const auto name_ptr = m.read_ptr(package_id + 16);
    const auto publisher_id_ptr =
        m.read_ptr(package_id + (m.cpu_is_64bit() ? 40u : 28u));
    if (name_ptr.is_err() || publisher_id_ptr.is_err() ||
        name_ptr.value() == 0 || publisher_id_ptr.value() == 0) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    const auto name = m.read_wide_string(name_ptr.value(), 51);
    const auto publisher_id =
        m.read_wide_string(publisher_id_ptr.value(), 14);
    if (name.is_err() || publisher_id.is_err() || name.value().empty() ||
        publisher_id.value().empty()) {
        m.set_return(error_codes::ERROR_INVALID_NAME);
        return;
    }

    const std::string family = name.value() + "_" + publisher_id.value();
    const u32 required = static_cast<u32>(family.size() + 1);
    const auto capacity = m.read_u32(length_ptr);
    if (capacity.is_err()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    if (m.write_u32(length_ptr, required).is_err()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    if (output == 0 || capacity.value() < required) {
        m.set_return(error_codes::ERROR_INSUFFICIENT_BUFFER);
        return;
    }
    if (m.write_wide_string(output, family).is_err()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    m.set_return(error_codes::ERROR_SUCCESS);
}

void Kernel32ExtManager::impl_PackageNameAndPublisherIdFromFamilyName(
    Marshaler& m) {
    // LONG PackageNameAndPublisherIdFromFamilyName(PCWSTR family,
    //   UINT32* nameLength, PWSTR name, UINT32* publisherLength,
    //   PWSTR publisherId)
    const GuestAddr family_ptr = m.arg_ptr(0);
    const GuestAddr name_length_ptr = m.arg_ptr(1);
    const GuestAddr name_output = m.arg_ptr(2);
    const GuestAddr publisher_length_ptr = m.arg_ptr(3);
    const GuestAddr publisher_output = m.arg_ptr(4);
    if (family_ptr == 0 || name_length_ptr == 0 ||
        publisher_length_ptr == 0) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    const auto family = m.read_wide_string(family_ptr, 256);
    if (family.is_err()) {
        m.set_return(error_codes::ERROR_INVALID_NAME);
        return;
    }
    const usize separator = family.value().rfind('_');
    if (separator == std::string::npos || separator == 0 ||
        separator + 1 >= family.value().size()) {
        m.set_return(error_codes::ERROR_INVALID_NAME);
        return;
    }
    const std::string name = family.value().substr(0, separator);
    const std::string publisher_id = family.value().substr(separator + 1);
    const u32 required_name = static_cast<u32>(name.size() + 1);
    const u32 required_publisher = static_cast<u32>(publisher_id.size() + 1);
    const auto name_capacity = m.read_u32(name_length_ptr);
    const auto publisher_capacity = m.read_u32(publisher_length_ptr);
    if (name_capacity.is_err() || publisher_capacity.is_err() ||
        m.write_u32(name_length_ptr, required_name).is_err() ||
        m.write_u32(publisher_length_ptr, required_publisher).is_err()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    if (name_output == 0 || publisher_output == 0 ||
        name_capacity.value() < required_name ||
        publisher_capacity.value() < required_publisher) {
        m.set_return(error_codes::ERROR_INSUFFICIENT_BUFFER);
        return;
    }
    if (m.write_wide_string(name_output, name).is_err() ||
        m.write_wide_string(publisher_output, publisher_id).is_err()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    m.set_return(error_codes::ERROR_SUCCESS);
}


void Kernel32ExtManager::impl_AppPolicyGetProcessTerminationMethod(Marshaler& m) {
    // LONG AppPolicyGetProcessTerminationMethod(HANDLE processToken,
    //                                          AppPolicyProcessTerminationMethod* policy);
    // For non-packaged apps, returns S_OK (0) and sets *policy = 0 (normal termination).
    (void)m.arg(0); // processToken
    GuestAddr policy_ptr = m.arg_ptr(1);
    if (policy_ptr != 0) {
        (void)m.write_u32(policy_ptr, 0); // AppPolicyProcessTerminationMethod_ExitProcess
    }
    m.set_return(0u); // S_OK
}

void Kernel32ExtManager::impl_AppPolicyGetThreadInitializationType(
    Marshaler& m) {
    // LONG AppPolicyGetThreadInitializationType(
    //   HANDLE processToken, AppPolicyThreadInitializationType* policy)
    // Unpackaged desktop processes have no automatic WinRT thread
    // initialization policy. Validate that the caller supplied an actual token
    // before publishing AppPolicyThreadInitializationType_None.
    const Handle token = static_cast<Handle>(m.arg(0));
    const GuestAddr policy = m.arg_ptr(1);
    if (token == NULL_HANDLE || policy == 0) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    if (m_handle_table == nullptr ||
        m_handle_table->get_type(token) != HandleType::Token) {
        m.set_return(error_codes::ERROR_INVALID_HANDLE);
        return;
    }
    if (m.write_u32(policy, 0).is_err()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    ipc::ipc_log(
        "AppPolicyGetThreadInitializationType token=0x%x -> None", token);
    m.set_return(error_codes::ERROR_SUCCESS);
}

} // namespace vitreo::winapi::kernel32
