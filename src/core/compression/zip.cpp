// SPDX-License-Identifier: LGPL-2.1-only
/// @file zip.cpp
/// @brief ZIP member extraction (see zip.hpp).

#include "core/compression/zip.hpp"

#include "core/compression/mszip.hpp"

#include <array>

namespace vitreo::compression::zip {

namespace {

constexpr u32 kEndOfCentralDirectory = 0x06054b50;
constexpr u32 kCentralFileHeader = 0x02014b50;
constexpr u32 kLocalFileHeader = 0x04034b50;
constexpr usize kEndRecordSize = 22;
constexpr usize kCentralHeaderSize = 46;
constexpr usize kLocalHeaderSize = 30;

u16 le16(std::span<const u8> b, usize at) {
    return static_cast<u16>(b[at] | (b[at + 1] << 8));
}

u32 le32(std::span<const u8> b, usize at) {
    return static_cast<u32>(b[at]) | (static_cast<u32>(b[at + 1]) << 8) |
           (static_cast<u32>(b[at + 2]) << 16) | (static_cast<u32>(b[at + 3]) << 24);
}

constexpr std::array<u32, 256> make_crc_table() {
    std::array<u32, 256> table{};
    for (u32 i = 0; i < 256; ++i) {
        u32 c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
    return table;
}

constexpr std::array<u32, 256> kCrcTable = make_crc_table();

}  // namespace

u32 crc32(std::span<const u8> bytes) noexcept {
    u32 c = 0xFFFFFFFFu;
    for (const u8 b : bytes) c = kCrcTable[(c ^ b) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

Result<std::vector<u8>, Error> extract_member(std::span<const u8> archive,
                                              std::string_view name) {
    using R = Result<std::vector<u8>, Error>;
    if (archive.size() < kEndRecordSize) return R::err(Error::InvalidFormat);

    // The end record sits at the very end, before a comment of at most
    // 65535 bytes; scan back for its signature.
    usize end_at = archive.size() - kEndRecordSize;
    const usize lowest = archive.size() > kEndRecordSize + 0xFFFF
                             ? archive.size() - kEndRecordSize - 0xFFFF
                             : 0;
    for (;;) {
        if (le32(archive, end_at) == kEndOfCentralDirectory &&
            end_at + kEndRecordSize + le16(archive, end_at + 20) == archive.size()) {
            break;
        }
        if (end_at == lowest) return R::err(Error::InvalidFormat);
        --end_at;
    }
    if (le16(archive, end_at + 4) != 0 || le16(archive, end_at + 6) != 0) {
        return R::err(Error::NotSupported);   // multi-disk archive
    }
    const u16 entries = le16(archive, end_at + 10);
    const u32 directory_size = le32(archive, end_at + 12);
    const u32 directory_at = le32(archive, end_at + 16);
    if (entries == 0xFFFF || directory_size == 0xFFFFFFFFu || directory_at == 0xFFFFFFFFu) {
        return R::err(Error::NotSupported);   // ZIP64
    }
    if (static_cast<u64>(directory_at) + directory_size > end_at) {
        return R::err(Error::InvalidFormat);
    }

    usize at = directory_at;
    for (u16 i = 0; i < entries; ++i) {
        if (at + kCentralHeaderSize > end_at || le32(archive, at) != kCentralFileHeader) {
            return R::err(Error::InvalidFormat);
        }
        const u16 flags = le16(archive, at + 8);
        const u16 method = le16(archive, at + 10);
        const u32 crc = le32(archive, at + 16);
        const u32 packed_size = le32(archive, at + 20);
        const u32 size = le32(archive, at + 24);
        const u16 name_length = le16(archive, at + 28);
        const u16 extra_length = le16(archive, at + 30);
        const u16 comment_length = le16(archive, at + 32);
        const u32 local_at = le32(archive, at + 42);
        const usize next = at + kCentralHeaderSize + name_length + extra_length + comment_length;
        if (next > end_at) return R::err(Error::InvalidFormat);
        const std::string_view member(
            reinterpret_cast<const char*>(archive.data() + at + kCentralHeaderSize), name_length);
        at = next;
        if (member != name) continue;

        if ((flags & 0x0001) != 0) return R::err(Error::NotSupported);   // encrypted
        if (packed_size == 0xFFFFFFFFu || size == 0xFFFFFFFFu || local_at == 0xFFFFFFFFu) {
            return R::err(Error::NotSupported);   // ZIP64
        }
        if (static_cast<u64>(local_at) + kLocalHeaderSize > directory_at ||
            le32(archive, local_at) != kLocalFileHeader) {
            return R::err(Error::InvalidFormat);
        }
        const usize data_at = local_at + kLocalHeaderSize + le16(archive, local_at + 26) +
                              le16(archive, local_at + 28);
        if (static_cast<u64>(data_at) + packed_size > directory_at) {
            return R::err(Error::InvalidFormat);
        }
        const std::span<const u8> packed = archive.subspan(data_at, packed_size);
        std::vector<u8> bytes;
        if (method == 0) {
            if (packed_size != size) return R::err(Error::InvalidFormat);
            bytes.assign(packed.begin(), packed.end());
        } else if (method == 8) {
            auto inflated = mszip::inflate_raw(packed, {}, size);
            if (inflated.is_err()) return R::err(Error::InvalidFormat);
            bytes = std::move(inflated).value();
        } else {
            return R::err(Error::NotSupported);
        }
        if (crc32(bytes) != crc) return R::err(Error::InvalidFormat);
        return R::ok(std::move(bytes));
    }
    return R::err(Error::NotFound);
}

}  // namespace vitreo::compression::zip
