// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file dbghelp_file_index.hpp
/// @brief SymSrvGetFileIndexInfo(W): the symbol-server index of an image
///        file, read from its PE headers and debug directory.
///
/// Contract: Learn SymSrvGetFileIndexInfo / SYMSRV_INDEX_INFO(W) (DbgHelp.h),
/// pecoff IMAGE_DEBUG_DIRECTORY (CodeView RSDS / NB10, MISC), and what Learn
/// leaves open measured by tools/oracle_probe/chrome_delayload_probe.c
/// (ssi_*, x86 = x64):
///  - sizeofstruct must be exactly 1608 (W) / 828 (A), else
///    ERROR_INVALID_PARAMETER, checked before the file is opened;
///  - a missing file: ERROR_FILE_NOT_FOUND / ERROR_PATH_NOT_FOUND; a relative
///    name is taken from the current directory only (no search);
///  - otherwise the structure is zeroed and `file` gets the name's last
///    component; a PE also fills timestamp (TimeDateStamp), size
///    (SizeOfImage), stripped (IMAGE_FILE_DEBUG_STRIPPED) and from its
///    debug directory guid / age / pdbfile (RSDS: the record's full path)
///    or sig / age / pdbfile (NB10) and dbgfile (MISC EXENAME);
///  - TRUE with last error 0 when the image is not stripped and names a PDB
///    or DBG file; FALSE with ERROR_BAD_EXE_FORMAT otherwise (not a PE, no
///    debug record, or IMAGE_FILE_DEBUG_STRIPPED), the fields still filled.
/// Known difference: Windows faults on a NULL SYMSRV_INDEX_INFO; this
/// returns FALSE with ERROR_INVALID_PARAMETER.

#include <vitreo/common.hpp>

#include <array>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace vitreo::winapi::inline dbghelp {

inline constexpr u32 kIndexInfoWSize = 1608;
inline constexpr u32 kIndexInfoASize = 828;

/// Random access to one file's bytes: false when [offset, offset+size) is
/// not entirely inside the file.
using FileReadAt = std::function<bool(u64 offset, std::span<u8> out)>;

struct FileIndexInfo {
    bool stripped{false};
    u32 timestamp{0};
    u32 size{0};
    std::string dbgfile;              ///< UTF-8
    std::string pdbfile;              ///< UTF-8
    std::array<u8, 16> guid{};
    u32 sig{0};
    u32 age{0};
};

/// Parse the image behind @p read (of @p file_size bytes). Returns true when
/// the result is the TRUE case above; @p out is filled either way.
[[nodiscard]] bool read_file_index(const FileReadAt& read, u64 file_size, FileIndexInfo& out);

/// The SYMSRV_INDEX_INFO(W) bytes for @p info with @p file_name in `file`.
[[nodiscard]] std::vector<u8> encode_index_info(const FileIndexInfo& info,
                                                const std::string& file_name, bool wide);

/// The last path component ('\\' or '/' separated; a drive prefix dropped).
[[nodiscard]] std::string file_name_part(const std::string& path);

}  // namespace vitreo::winapi::dbghelp
