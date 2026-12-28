// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <span>
#include <vector>
#include <vitreo/common.hpp>

namespace vitreo::graphics {

/// Decode a GIF image's joined data sub-blocks (GIF89a, appendix F) into at
/// least @p count palette indices, or fewer when the data ends early. False
/// for a code size outside 2..11 or a code the table does not hold; @p out
/// then keeps what was decoded before it.
bool gif_lzw_decode(std::span<const u8> data, u8 min_size, usize count,
                    std::vector<u8>& out);

/// Put the rows of an interlaced GIF image (four passes) in display order.
void gif_deinterlace(std::vector<u8>& indices, usize width, usize height);

}  // namespace vitreo::graphics
