#pragma once
/// @file nt_query_attributes_file.hpp
/// @brief ntdll!NtQueryAttributesFile and ntdll!NtQueryFullAttributesFile,
///        x86 and x64.

#include <functional>
#include <optional>
#include <string>

#include "winapi/core/marshaler.hpp"

namespace vitreo::winapi::inline ntdll {

/// What GetFileAttributesEx reports for a file or directory.
struct NtFileAttributes {
    u32 attributes;
    u64 creation_time;
    u64 last_access_time;
    u64 last_write_time;
    u64 size;
};

/// What the two services need from the rest of the runtime.
struct NtQueryAttributesFileHost {
    /// The attributes of the file or directory at a Win32 path ("C:\a\b"),
    /// or nullopt when nothing is there.
    std::function<std::optional<NtFileAttributes>(const std::string& win32_path)> attributes;
    /// The Win32 path a file or directory handle was opened on: empty for a
    /// handle that is not an open file or directory at all.
    std::function<std::string(u64 handle)> handle_path;
    /// "\Device\HarddiskVolume3\a\b" as "C:\a\b", or nullopt when the device
    /// names no drive.
    std::function<std::optional<std::string>(const std::string& nt_device_path)> device_to_win32;
    /// Whether "C:" names a drive.
    std::function<bool(char letter)> drive_exists;
};

/// NTSTATUS NtQueryAttributesFile(POBJECT_ATTRIBUTES, PFILE_BASIC_INFORMATION).
void query_attributes_file(Marshaler& m, const NtQueryAttributesFileHost& host);
/// NTSTATUS NtQueryFullAttributesFile(POBJECT_ATTRIBUTES,
///     PFILE_NETWORK_OPEN_INFORMATION).
void query_full_attributes_file(Marshaler& m, const NtQueryAttributesFileHost& host);

/// Install the host the ntdll exports use (wired once by the DLL registry).
void set_query_attributes_file_host(NtQueryAttributesFileHost host);
[[nodiscard]] const NtQueryAttributesFileHost& query_attributes_file_host();

}  // namespace vitreo::winapi::ntdll
