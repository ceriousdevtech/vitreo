// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file shell_link_format.hpp
/// @brief The Shell Link (.lnk) binary format: reading and writing the
///        [MS-SHLLINK] structures behind CLSID_ShellLink's IPersistFile and
///        IPersistStream.
///
/// Sources: [MS-SHLLINK] (Microsoft Open Specifications) 2.1 ShellLinkHeader,
/// 2.2 LinkTargetIDList, 2.3 LinkInfo, 2.4 StringData, 2.5 ExtraData. The
/// shell items inside a LinkTargetIDList are shell-namespace data the
/// specification leaves to the data source; their layout (My Computer root,
/// volume item, file-entry items with the 0xBEEF0004 extension holding the
/// long name) is the one Windows writes, measured by
/// tools/oracle_probe/shelllink_load_probe.c (and its IDList dump), and the
/// Load results for every case (what GetPath returns for links without a
/// LinkTargetIDList, truncation, malformed headers) are in
/// tests/oracle_data/shelllink_load_probe{32,64}.expected.

#include <vitreo/common.hpp>

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ole32::shell_link {

// [MS-SHLLINK] 2.1.1 LinkFlags.
constexpr u32 kHasLinkTargetIDList = 0x00000001u;
constexpr u32 kHasLinkInfo = 0x00000002u;
constexpr u32 kHasName = 0x00000004u;
constexpr u32 kHasRelativePath = 0x00000008u;
constexpr u32 kHasWorkingDir = 0x00000010u;
constexpr u32 kHasArguments = 0x00000020u;
constexpr u32 kHasIconLocation = 0x00000040u;
constexpr u32 kIsUnicode = 0x00000080u;
constexpr u32 kForceNoLinkInfo = 0x00000100u;
// [MS-SHLLINK] 2.5.7 PropertyStoreDataBlock signature.
constexpr u32 kPropertyStoreSignature = 0xA0000009u;

/// What the target's file system entry looked like when the link was made
/// (header FileAttributes / times / FileSize; also the IDList's last item).
struct TargetFacts {
    bool exists{false};
    bool directory{false};
    u32 attributes{0};
    u64 creation_time{0}, access_time{0}, write_time{0};  ///< FILETIME
    u64 size{0};
};

/// Everything a Shell Link stores that IShellLink exposes.
struct LinkData {
    u32 flags{0};
    TargetFacts facts;
    i32 icon_index{0};
    u32 show_cmd{1};       ///< SW_SHOWNORMAL when no link was loaded (measured)
    u16 hotkey{0};
    /// The target as GetPath reports it: from the LinkTargetIDList (measured:
    /// Windows ignores RelativePath and LinkInfo for GetPath).
    std::string target;
    std::string description, relative_path, working_dir, arguments, icon_location;
    /// The PropertyStoreDataBlock's serialized property storages (the bytes
    /// after BlockSize and BlockSignature), empty when absent.
    std::vector<u8> property_storage;
};

/// Pulls up to @p size bytes into @p out, returning how many arrived (a
/// short count is the end of the data).
using Reader = std::function<usize(u8* out, usize size)>;

/// Read a Shell Link. Returns the HRESULT IPersistFile::Load /
/// IPersistStream::Load give (measured): S_OK, also for no bytes at all or a
/// truncated StringData / ExtraData; E_FAIL for a short or invalid header;
/// HRESULT_FROM_WIN32(ERROR_NOT_FOUND) for a truncated LinkTargetIDList.
/// @p out is reset first, as Windows resets the object even when Load fails.
/// @p unresolved receives a description of anything present that Vitreo
/// could not turn into IShellLink state (for a one-time UNIMPLEMENTED log).
[[nodiscard]] u32 read_link(const Reader& read, LinkData& out, std::string& unresolved);

/// Serialize @p data (the target's IDList built from data.target and
/// data.facts). @p link_path is where the link is being saved, for its
/// RelativePath; empty for a stream. @p unresolved as for read_link.
[[nodiscard]] std::vector<u8> write_link(const LinkData& data, const std::string& link_path,
                                         std::string& unresolved);

/// The LinkTargetIDList bytes (IDListSize excluded) Windows writes for a
/// file-system path, or nullopt for a path it cannot describe (not
/// "<drive>:\...").
[[nodiscard]] std::optional<std::vector<u8>> build_idlist(const std::string& path,
                                                          const TargetFacts& facts);
/// The file-system path an IDList names, or nullopt for an IDList that is
/// not My Computer \ <volume> \ <file entries>.
[[nodiscard]] std::optional<std::string> idlist_path(const std::vector<u8>& idlist);
/// RelativePath from the folder of @p link_path to @p target ("..\..\x"),
/// or empty when they are on different drives.
[[nodiscard]] std::string relative_path(const std::string& link_path, const std::string& target);

}  // namespace vitreo::winapi::ole32::shell_link
