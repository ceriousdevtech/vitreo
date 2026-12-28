// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file file_name_information.hpp
/// @brief FILE_NAME_INFORMATION, as NtQueryInformationFile and
///        GetFileInformationByHandleEx(FileNameInfo) fill it.
///
/// Measured on Windows 11, x64 and x86 alike, for files, directories, volume
/// roots and pipes (tools/oracle_probe/nt_file_name_information_probe.c).

#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline ntdll {

/// "C:\dir\a.txt" as the volume names it: "\dir\a.txt", "\" for the root, and
/// no separator behind a directory.
[[nodiscard]] inline std::string volume_relative_name(std::string path) {
    if (path.size() >= 2 && path[1] == ':') path.erase(0, 2);
    if (path.empty() || path[0] != '\\') path.insert(path.begin(), '\\');
    while (path.size() > 1 && (path.back() == '\\' || path.back() == '/')) path.pop_back();
    return path;
}

struct FileNameInformationBytes {
    std::vector<u8> bytes;   ///< what goes to the caller, the length field first
    bool complete{true};     ///< false: the name goes on behind the buffer
};

/// The structure for @p name in a buffer of @p size bytes. The length field
/// always tells the whole name and as much of the name follows as fits.
/// nullopt when the buffer is smaller than the structure's 8 bytes.
[[nodiscard]] inline std::optional<FileNameInformationBytes>
file_name_information_bytes(std::string_view name, u32 size) {
    if (size < 8) return std::nullopt;
    const std::vector<u16> wide = utf8_to_utf16(name);
    const u32 length = static_cast<u32>(wide.size() * sizeof(u16));
    const u32 copied = std::min(length, size - 4);
    FileNameInformationBytes out{std::vector<u8>(4 + copied), copied == length};
    std::memcpy(out.bytes.data(), &length, 4);
    if (copied != 0) std::memcpy(out.bytes.data() + 4, wide.data(), copied);
    return out;
}

} // namespace vitreo::winapi::ntdll
