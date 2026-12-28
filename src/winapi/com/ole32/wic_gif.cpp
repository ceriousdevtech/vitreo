// SPDX-License-Identifier: LGPL-2.1-only
#include "wic_gif.hpp"

#include "graphics/common/gif_lzw.hpp"

#include <algorithm>
#include <cstring>

namespace vitreo::winapi::inline ole32 {

namespace {

constexpr u32 kEInvalidArg = 0x80070057u;
constexpr u32 kBadImage = 0x88982F60u;
constexpr u32 kFrameMissing = 0x88982F62u;
constexpr u32 kStreamRead = 0x88982F72u;

// Windows SDK wincodecsdk.h, GUID_MetadataFormat*.
constexpr Guid kLogicalScreenDescriptor{
    0xe256031e, 0x6299, 0x4929, {0xb9, 0x8d, 0x5a, 0xc8, 0x84, 0xaf, 0xba, 0x92}};
constexpr Guid kImageDescriptor{
    0xbd2bb086, 0x4d52, 0x48dd, {0x96, 0x77, 0xdb, 0x48, 0x3e, 0x85, 0xae, 0x8f}};
constexpr Guid kGraphicControl{
    0x2a25cad8, 0xdeeb, 0x4c69, {0xa7, 0x88, 0x0e, 0xc2, 0x26, 0x6d, 0xca, 0xfd}};
constexpr Guid kApplication{
    0x2e043dc2, 0xc967, 0x4e05, {0x87, 0x5e, 0x61, 0x8b, 0xf6, 0x7e, 0x85, 0xc3}};
constexpr Guid kComment{
    0xc4b6e0e0, 0xcfb4, 0x4ad3, {0xab, 0x33, 0x9a, 0xad, 0x23, 0x55, 0xa3, 0x4a}};
constexpr Guid kUnknown{
    0xa45e592f, 0x9078, 0x4a7c, {0xad, 0xb5, 0x4e, 0xdc, 0x4f, 0xd6, 0x1b, 0x1f}};

constexpr u16 kUi2 = 18, kUi1 = 17, kBool = 11, kLpstr = 30, kBytes = 0x1000 | kUi1;

/// Reads forward through the file; `ok` turns false at its end.
struct Reader {
    std::span<const u8> bytes;
    usize at{0};
    bool ok{true};

    std::span<const u8> take(usize count) {
        if (!ok || bytes.size() - at < count) {
            ok = false;
            return {};
        }
        const auto part = bytes.subspan(at, count);
        at += count;
        return part;
    }
    u8 byte() {
        const auto one = take(1);
        return ok ? one[0] : 0;
    }
    /// Data sub-blocks up to the empty one; a block cut short is dropped.
    std::vector<std::span<const u8>> blocks() {
        std::vector<std::span<const u8>> parts;
        while (const u8 size = byte()) {
            const auto part = take(size);
            if (!ok) break;
            parts.push_back(part);
        }
        return parts;
    }
};

u16 le16(std::span<const u8> bytes, usize at) {
    return static_cast<u16>(bytes[at] | (bytes[at + 1] << 8));
}

std::vector<u32> colors(std::span<const u8> rgb) {
    std::vector<u32> table;
    for (usize i = 0; i + 2 < rgb.size(); i += 3)
        table.push_back(0xff000000u | (u32{rgb[i]} << 16) | (u32{rgb[i + 1]} << 8) | rgb[i + 2]);
    return table;
}

std::vector<u8> copy(std::span<const u8> bytes) { return {bytes.begin(), bytes.end()}; }

MetadataBlock screen_block(std::span<const u8> header) {
    const u8 flags = header[10];
    return {u"logscrdesc",
            kLogicalScreenDescriptor,
            {{u"Signature", 1, {kBytes, 0, copy(header.first(6))}},
             {u"Width", 2, {kUi2, le16(header, 6), {}}},
             {u"Height", 3, {kUi2, le16(header, 8), {}}},
             {u"GlobalColorTableFlag", 4, {kBool, u32(flags >> 7), {}}},
             {u"ColorResolution", 5, {kUi1, u32((flags >> 4) & 7), {}}},
             {u"SortFlag", 6, {kBool, u32((flags >> 3) & 1), {}}},
             {u"GlobalColorTableSize", 7, {kUi1, u32(flags & 7), {}}},
             {u"BackgroundColorIndex", 8, {kUi1, header[11], {}}},
             {u"PixelAspectRatio", 9, {kUi1, header[12], {}}}}};
}

MetadataBlock image_block(std::span<const u8> descriptor) {
    const u8 flags = descriptor[8];
    return {u"imgdesc",
            kImageDescriptor,
            {{u"Left", 1, {kUi2, le16(descriptor, 0), {}}},
             {u"Top", 2, {kUi2, le16(descriptor, 2), {}}},
             {u"Width", 3, {kUi2, le16(descriptor, 4), {}}},
             {u"Height", 4, {kUi2, le16(descriptor, 6), {}}},
             {u"LocalColorTableFlag", 5, {kBool, u32(flags >> 7), {}}},
             {u"InterlaceFlag", 6, {kBool, u32((flags >> 6) & 1), {}}},
             {u"SortFlag", 7, {kBool, u32((flags >> 5) & 1), {}}},
             {u"LocalColorTableSize", 8, {kUi1, u32(flags & 7), {}}}}};
}

MetadataBlock extension_block(u8 label, const std::vector<std::span<const u8>>& parts) {
    if (label == 0xf9 && !parts.empty() && parts[0].size() >= 4) {
        const auto& p = parts[0];
        return {u"grctlext",
                kGraphicControl,
                {{u"Disposal", 1, {kUi1, u32((p[0] >> 2) & 7), {}}},
                 {u"UserInputFlag", 2, {kBool, u32((p[0] >> 1) & 1), {}}},
                 {u"TransparencyFlag", 3, {kBool, u32(p[0] & 1), {}}},
                 {u"Delay", 4, {kUi2, le16(p, 1), {}}},
                 {u"TransparentColorIndex", 5, {kUi1, p[3], {}}}}};
    }
    std::vector<u8> joined;
    if (label == 0xff && !parts.empty()) {
        // Data keeps each sub-block's length byte.
        for (usize i = 1; i < parts.size(); ++i) {
            joined.push_back(static_cast<u8>(parts[i].size()));
            joined.insert(joined.end(), parts[i].begin(), parts[i].end());
        }
        return {u"appext",
                kApplication,
                {{u"Application", 1, {kBytes, 0, copy(parts[0])}},
                 {u"Data", 2, {kBytes, 0, std::move(joined)}}}};
    }
    if (label == 0xfe) {
        for (const auto& part : parts) joined.insert(joined.end(), part.begin(), part.end());
        return {u"commentext", kComment, {{u"TextEntry", 1, {kLpstr, 0, std::move(joined)}}}};
    }
    return {u"unknown", kUnknown, {}};
}

}  // namespace

bool is_gif(std::span<const u8> bytes) {
    return bytes.size() >= 6 && (std::memcmp(bytes.data(), "GIF87a", 6) == 0 ||
                                 std::memcmp(bytes.data(), "GIF89a", 6) == 0);
}

u32 parse_gif_file(std::span<const u8> bytes, GifFile& file) {
    Reader in{bytes};
    const auto header = in.take(13);
    if (!in.ok) return kStreamRead;
    MetadataBlocks global{screen_block(header)};
    file.table = {0xff000000u, 0xffffffffu};
    if (header[10] & 0x80) file.table = colors(in.take(usize{3} << ((header[10] & 7) + 1)));
    if (!in.ok) return kStreamRead;

    // A graphic control's transparent index stays in force for later images
    // that have no graphic control of their own.
    i32 transparent = -1;
    MetadataBlocks pending;
    const auto read_image = [&]() -> u32 {
        const auto descriptor = in.take(9);
        if (!in.ok) return kStreamRead;
        GifFrame frame;
        frame.width = le16(descriptor, 4);
        frame.height = le16(descriptor, 6);
        frame.interlaced = descriptor[8] & 0x40;
        frame.transparent = transparent;
        if (frame.empty() && file.frames.empty()) return kBadImage;
        frame.table = descriptor[8] & 0x80
                          ? colors(in.take(usize{3} << ((descriptor[8] & 7) + 1)))
                          : file.table;
        frame.code_size = in.byte();
        if (!in.ok || frame.code_size > 8) return kEInvalidArg;
        for (const auto& part : in.blocks()) frame.data.insert(frame.data.end(), part.begin(), part.end());
        if (!frame.empty()) pending.insert(pending.begin(), image_block(descriptor));
        frame.metadata = std::make_shared<MetadataBlocks>(std::move(pending));
        pending = {};
        file.frames.push_back(std::move(frame));
        return in.ok ? 0 : kStreamRead;
    };
    u32 status = 0;
    while (!status) {
        const u8 tag = in.byte();
        if (!in.ok) {
            status = kStreamRead;
        } else if (tag == 0x2c) {
            status = read_image();
        } else if (tag == 0x21) {
            const u8 label = in.byte();
            const auto parts = in.blocks();
            if (!in.ok) {
                status = kStreamRead;
                break;
            }
            auto block = extension_block(label, parts);
            const bool control = block.name == u"grctlext";
            if (control) transparent = parts[0][0] & 1 ? parts[0][3] : -1;
            // Before the first image only graphic controls belong to it.
            (control || !file.frames.empty() ? pending : global).push_back(std::move(block));
        } else {
            status = kFrameMissing;  // the trailer, or data that is no block
        }
    }
    if (file.frames.empty()) return status;
    file.end_status = status;
    file.metadata = std::make_shared<MetadataBlocks>(std::move(global));
    return 0;
}

std::vector<u32> gif_palette(std::vector<u32> table, i32 transparent) {
    if (transparent < 0) return table;
    if (table.size() <= static_cast<usize>(transparent)) table.resize(transparent + 1, 0xff000000u);
    table[transparent] &= 0x00ffffffu;
    return table;
}

namespace {
/// Where row @p y of an interlaced image of @p height rows comes in the file:
/// every 8th from 0, every 8th from 4, every 4th from 2, every 2nd from 1.
usize interlaced_position(usize y, usize height) {
    const usize first = (height + 7) / 8, second = (height + 3) / 8, third = (height + 1) / 4;
    if (y % 8 == 0) return y / 8;
    if (y % 8 == 4) return first + y / 8;
    if (y % 4 == 2) return first + second + y / 4;
    return first + second + third + y / 2;
}
}  // namespace

std::vector<u8> GifPixels::rows(const GifFrame& frame, u32 index, usize first, usize count) {
    const usize width = frame.width;
    const auto position = [&](usize y) {
        return frame.interlaced ? interlaced_position(y, frame.height) : y;
    };
    usize last = 0;
    for (usize y = first; y < first + count; ++y) last = std::max(last, position(y));
    std::vector<u8> out(count * width, 0);
    const std::lock_guard guard(m_lock);
    if (const usize needed = (last + 1) * width; m_frame != index || m_asked < needed) {
        // A second request for a frame is one of many strips: decode the rest.
        m_asked = m_frame == index ? width * frame.height : needed;
        m_frame = index;
        (void)::vitreo::graphics::gif_lzw_decode(frame.data, frame.code_size, m_asked, m_decoded);
    }
    // Data that ends early leaves the first color.
    for (usize y = 0; y < count; ++y) {
        const usize at = position(first + y) * width;
        if (at >= m_decoded.size()) continue;
        std::copy_n(m_decoded.begin() + static_cast<std::ptrdiff_t>(at),
                    std::min(width, m_decoded.size() - at),
                    out.begin() + static_cast<std::ptrdiff_t>(y * width));
    }
    return out;
}

}  // namespace vitreo::winapi::ole32
