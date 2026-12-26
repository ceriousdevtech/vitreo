// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file seven_zip.hpp
/// @brief Reading members out of a 7z archive, including one embedded in a
///        self-extracting executable.
///
/// The container is the one 7-Zip's DOC/7zFormat.txt describes: the 32-byte
/// signature header (signature, version, StartHeaderCRC, NextHeaderOffset,
/// NextHeaderSize, NextHeaderCRC), packed streams, and the Header (or a
/// kEncodedHeader whose StreamsInfo decodes to it). Method IDs are those of
/// DOC/Methods.txt. Decoded: Copy (00), LZMA (03 01 01) and BCJ2
/// (03 03 01 1B, four packed streams), in any folder graph the bind pairs
/// describe. Other methods (LZMA2, PPMd, filters, AES) and external or
/// multi-volume archives are refused with NotSupported, never guessed at.
///
/// A member is extracted by decoding its folder from the start and keeping
/// only the member's bytes, so a member near the end of a multi-GiB solid
/// folder costs one pass and the folder's dictionary, not its size.

#include <vitreo/common.hpp>

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::compression::seven_zip {

struct Entry {
    std::string name;             ///< UTF-8, separators as stored
    u64 size = 0;
    bool has_stream = false;      ///< false for directories and empty files
    bool is_directory = false;
    std::optional<u32> crc;       ///< CRC-32 of the data, when the archive records it
    u32 folder = 0;               ///< meaningful when has_stream
    u64 offset_in_folder = 0;     ///< meaningful when has_stream
};

class Archive {
public:
    /// Parse an archive. @p image may start with the signature header or be
    /// a self-extracting program that carries the archive after its code
    /// (the first signature whose StartHeaderCRC and NextHeaderCRC both
    /// verify is used). The returned Archive keeps a view of @p image.
    [[nodiscard]] static Result<Archive, Error> parse(std::span<const u8> image);

    [[nodiscard]] const std::vector<Entry>& entries() const noexcept { return entries_; }

    /// The member named @p name ('\\' and '/' are interchangeable, case is
    /// significant), CRC-checked when the archive records a CRC. NotFound
    /// when there is no such member.
    [[nodiscard]] Result<std::vector<u8>, Error> extract(std::string_view name) const;

    struct Coder {
        std::vector<u8> method;
        u32 num_in = 1;     ///< packed side
        u32 num_out = 1;    ///< unpacked side
        std::vector<u8> properties;
    };
    struct Folder {
        std::vector<Coder> coders;
        std::vector<std::pair<u32, u32>> bind_pairs;   ///< (in index, out index)
        std::vector<u32> packed_in;                    ///< in indices fed by pack streams
        std::vector<u64> unpack_sizes;                 ///< one per out stream
        std::optional<u32> crc;
        u32 first_pack_stream = 0;
    };

private:
    std::span<const u8> archive_;        ///< from the signature header on
    std::vector<u64> pack_offsets_;      ///< absolute in archive_
    std::vector<u64> pack_sizes_;
    std::vector<Folder> folders_;
    std::vector<Entry> entries_;

    friend struct ArchiveParser;
    friend struct FolderDecoder;
};

}  // namespace vitreo::compression::seven_zip
