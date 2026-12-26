// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file zip.hpp
/// @brief Reading one member out of a ZIP archive (a NuGet .nupkg is one).
///
/// The format is PKWARE's APPNOTE.TXT: the end-of-central-directory record
/// (4.3.16) locates the central directory, whose file headers (4.3.12) give
/// each member's name, method, CRC-32, sizes and local-header offset; the
/// data follows the local file header (4.3.7). Supported: methods 0 (stored)
/// and 8 (deflate, RFC 1951), single-disk archives. Encrypted members,
/// ZIP64 sizes and other methods are refused rather than guessed at.

#include <vitreo/common.hpp>

#include <span>
#include <string_view>
#include <vector>

namespace vitreo::compression::zip {

/// The bytes of the member named exactly @p name ('/'-separated, as stored),
/// CRC-checked. NotFound when there is no such member, NotSupported for a
/// member this reader does not decode, InvalidFormat for a damaged archive.
[[nodiscard]] Result<std::vector<u8>, Error> extract_member(std::span<const u8> archive,
                                                            std::string_view name);

/// CRC-32 (ISO-HDLC, the polynomial APPNOTE 4.4.7 uses).
[[nodiscard]] u32 crc32(std::span<const u8> bytes) noexcept;

}  // namespace vitreo::compression::zip
