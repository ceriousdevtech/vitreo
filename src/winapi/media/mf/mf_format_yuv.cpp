// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_format_yuv.cpp
/// @brief evr.dll MFIsFormatYUV: the FOURCCs Windows recognises as YUV.

#include "winapi/media/mf/mf_format_yuv.hpp"

#include <array>

namespace vitreo::winapi::inline mf {

namespace {

constexpr u32 fourcc(char a, char b, char c, char d) {
    return static_cast<u32>(static_cast<u8>(a)) | (static_cast<u32>(static_cast<u8>(b)) << 8) |
           (static_cast<u32>(static_cast<u8>(c)) << 16) | (static_cast<u32>(static_cast<u8>(d)) << 24);
}

// Recorded "MFIsFormatYUV fourcc: ..." =1 entries (the rest of the probe's
// candidates, e.g. YVYU, I420, IYUV, NV21, v210, Y410, are =0, and
// "MFIsFormatYUV numeric 0..1000 true: none").
constexpr std::array<u32, 20> k_yuv_fourccs = {
    fourcc('A', 'I', '4', '4'), fourcc('I', 'A', '4', '4'), fourcc('A', 'Y', 'U', 'V'), fourcc('Y', 'U', 'Y', '2'),
    fourcc('U', 'Y', 'V', 'Y'), fourcc('N', 'V', '1', '1'), fourcc('N', 'V', '1', '2'), fourcc('Y', 'V', '1', '2'),
    fourcc('I', 'M', 'C', '1'), fourcc('I', 'M', 'C', '2'), fourcc('I', 'M', 'C', '3'), fourcc('I', 'M', 'C', '4'),
    fourcc('P', '0', '1', '0'), fourcc('P', '0', '1', '6'), fourcc('P', '2', '1', '0'), fourcc('P', '2', '1', '6'),
    fourcc('Y', '2', '1', '0'), fourcc('Y', '2', '1', '6'), fourcc('N', 'V', '2', '4'), fourcc('4', '2', '0', 'O'),
};

}  // namespace

u32 mf_is_format_yuv(u32 format) {
    for (const u32 f : k_yuv_fourccs)
        if (f == format) return 1;
    return 0;
}

}  // namespace vitreo::winapi::mf
