// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file wic_metadata.hpp
/// @brief A decoded image's metadata blocks and the WIC query language over
/// them (Learn: "Metadata Query Language Overview"). Error codes are the ones
/// tests/oracle_data/wic_gif_probe{32,64}.expected records.

#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <vitreo/common.hpp>
#include <vitreo/guid.hpp>

namespace vitreo::winapi::inline ole32 {

/// One value as IWICMetadataQueryReader::GetMetadataByName reports it: `type`
/// is the PROPVARIANT's vt; numbers are in `number`, strings and byte vectors
/// in `bytes`.
struct MetadataValue {
    u16 type{0};
    u32 number{0};
    std::vector<u8> bytes;
};

struct MetadataItem {
    std::u16string_view name;
    u32 id{0};  ///< WICGif*Properties value; "{ushort=id}" selects it too
    MetadataValue value;
};

struct MetadataBlock {
    std::u16string_view name;  ///< "logscrdesc", "imgdesc", ...
    Guid format{};             ///< GUID_MetadataFormat*
    std::vector<MetadataItem> items;
};

using MetadataBlocks = std::vector<MetadataBlock>;

struct MetadataMatch {
    u32 status{0};                     ///< S_OK when `item` or `block` is set
    const MetadataItem* item{nullptr};
    std::optional<usize> block;        ///< the path names a whole block
};

/// Resolve @p path against all of @p blocks, or, for a reader GetMetadataByName
/// returned for one block, against the block with index @p inside.
MetadataMatch find_metadata(const MetadataBlocks& blocks, std::optional<usize> inside,
                            std::u16string_view path);

/// The query names one level down, as IWICMetadataQueryReader::GetEnumerator
/// lists them ("/appext", "/[1]appext", or "/Width" inside a block).
std::vector<std::u16string> metadata_names(const MetadataBlocks& blocks,
                                           std::optional<usize> inside);

}  // namespace vitreo::winapi::ole32
