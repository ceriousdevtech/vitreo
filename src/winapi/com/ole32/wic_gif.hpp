// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file wic_gif.hpp
/// @brief The GIF container (GIF87a / GIF89a) as Windows' WIC GIF decoder
/// presents it. Layout: the W3C-hosted GIF89a specification; which block goes
/// to the decoder or a frame, the palettes and what damaged files report:
/// tests/oracle_data/wic_gif_probe{32,64}.expected.

#include "wic_metadata.hpp"

#include <memory>
#include <mutex>
#include <span>

namespace vitreo::winapi::inline ole32 {

struct GifFrame {
    u16 width{0}, height{0};
    bool interlaced{false};
    i32 transparent{-1};      ///< index the pixels treat as transparent
    std::vector<u32> table;   ///< the image's own colors, or the global ones
    u8 code_size{0};
    std::vector<u8> data;     ///< joined data sub-blocks
    std::shared_ptr<const MetadataBlocks> metadata;

    [[nodiscard]] bool empty() const { return !width || !height; }
};

struct GifFile {
    std::vector<u32> table;   ///< global colors, or black and white
    std::vector<GifFrame> frames;
    std::shared_ptr<const MetadataBlocks> metadata;
    u32 end_status{0};        ///< what asking for a later frame reports
};

[[nodiscard]] bool is_gif(std::span<const u8> bytes);

/// Read every frame. A file that ends early or holds a damaged later frame
/// keeps the frames before it. The result is the HRESULT of creating the
/// decoder, which fails when the first frame is unusable.
[[nodiscard]] u32 parse_gif_file(std::span<const u8> bytes, GifFile& file);

/// @p table as IWICPalette colors, with @p transparent (-1: none) cleared to
/// alpha 0; a table without that index is extended to it with black.
[[nodiscard]] std::vector<u32> gif_palette(std::vector<u32> table, i32 transparent);

/// The palette indexes of the frame of a file that was last asked for, as far as
/// they had to be decoded. A program that copies a frame in strips decodes it
/// twice at most.
class GifPixels {
public:
    /// Rows @p first to @p first + @p count of @p frame, number @p index of the
    /// file. They must be rows of it.
    [[nodiscard]] std::vector<u8> rows(const GifFrame& frame, u32 index, usize first, usize count);

private:
    std::mutex m_lock;
    u32 m_frame{~0u};
    usize m_asked{0};
    std::vector<u8> m_decoded;  ///< in the order of the file
};

}  // namespace vitreo::winapi::ole32
