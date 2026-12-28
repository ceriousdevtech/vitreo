// SPDX-License-Identifier: LGPL-2.1-only
// Expected values: the GIF89a specification, appendix E (interlaced images)
// and appendix F (variable-length-code LZW compression).

#include "graphics/common/gif_lzw.hpp"
#include "winapi/com/ole32/wic_gif.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

using namespace vitreo;
using graphics::gif_lzw_decode;
using winapi::ole32::GifFrame;
using winapi::ole32::GifPixels;

namespace {

constexpr u8 kCodeSize = 2;  // colors 0..3, clear 4, end 5, first free code 6

std::vector<u8> packed(const std::vector<u32>& codes, u32 bits = 3) {
    std::vector<u8> out;
    u32 held = 0, count = 0;
    for (const u32 code : codes) {
        held |= code << count;
        for (count += bits; count >= 8; count -= 8, held >>= 8) out.push_back(static_cast<u8>(held));
    }
    if (count != 0) out.push_back(static_cast<u8>(held));
    return out;
}

/// Every pixel after a clear code: no code is ever longer than three bits.
std::vector<u8> encoded(const std::vector<u8>& pixels) {
    std::vector<u32> codes;
    for (const u8 pixel : pixels) {
        codes.push_back(4);
        codes.push_back(pixel);
    }
    codes.push_back(5);
    return packed(codes);
}

}  // namespace

TEST(GifLzwTest, ACodeTheTableDoesNotHoldEndsTheImage) {
    std::vector<u8> out;
    // 6 is the entry being made: the text before it and that text's first byte.
    EXPECT_TRUE(gif_lzw_decode(packed({4, 1, 6, 2}), kCodeSize, 4, out));
    EXPECT_EQ(out, (std::vector<u8>{1, 1, 1, 2}));
    // 7 with 6 next. It would become an entry that begins with itself.
    EXPECT_FALSE(gif_lzw_decode(packed({4, 0, 7, 0, 7}), kCodeSize, 100, out));
    EXPECT_EQ(out, (std::vector<u8>{0}));
    EXPECT_FALSE(gif_lzw_decode(packed({4, 0, 7, 6, 7}), kCodeSize, 100, out));
    EXPECT_EQ(out, (std::vector<u8>{0}));
}

TEST(GifPixelsTest, EveryStripOfAFrameHasItsRows) {
    constexpr u16 kWidth = 3;
    const auto color = [](usize x, usize y) { return static_cast<u8>((y * 5 + x) % 4); };
    for (const bool interlaced : {false, true}) {
        for (u16 height = 1; height <= 20; ++height) {
            std::vector<usize> order;
            if (interlaced) {
                for (const auto& [start, step] : {std::pair{0, 8}, {4, 8}, {2, 4}, {1, 2}}) {
                    for (int y = start; y < height; y += step) order.push_back(static_cast<usize>(y));
                }
            } else {
                for (usize y = 0; y < height; ++y) order.push_back(y);
            }
            std::vector<u8> file;
            for (const usize y : order) {
                for (usize x = 0; x < kWidth; ++x) file.push_back(color(x, y));
            }
            for (const bool cut : {false, true}) {
                SCOPED_TRACE(::testing::Message() << "interlaced " << interlaced << " height "
                                                  << height << " cut " << cut);
                // Cut in the middle of the last row of the file.
                std::vector<u8> there = file;
                if (cut) there.resize(there.size() - 2);
                GifFrame frame;
                frame.width = kWidth;
                frame.height = height;
                frame.interlaced = interlaced;
                frame.code_size = kCodeSize;
                frame.data = encoded(there);
                GifFrame other = frame;
                other.data = encoded(std::vector<u8>(file.size(), 3));
                GifPixels pixels;
                for (usize count = 1; count <= height; ++count) {
                    for (usize first = 0; first + count <= height; ++first) {
                        std::vector<u8> expected;
                        for (usize y = first; y < first + count; ++y) {
                            for (usize x = 0; x < kWidth; ++x) {
                                const bool missing = cut && y == order.back() && x > 0;
                                expected.push_back(missing ? u8{0} : color(x, y));
                            }
                        }
                        ASSERT_EQ(pixels.rows(frame, 0, first, count), expected)
                            << "rows " << first << " + " << count;
                        if ((first + count) % 3 == 0) {
                            const auto rows = pixels.rows(other, 1, first, count);
                            ASSERT_TRUE(std::all_of(rows.begin(), rows.end(), [](u8 c) { return c == 3; }));
                        }
                    }
                }
            }
        }
    }
}
