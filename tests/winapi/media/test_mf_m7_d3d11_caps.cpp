// SPDX-License-Identifier: LGPL-2.1-only
//
// With the gate's decoder caps, NV12 / P010 report
// D3D11_FORMAT_SUPPORT_DECODER_OUTPUT and accept D3D11_BIND_DECODER as the
// decoder-capable adapter does (recorded tests/oracle_data/
// mf_m7_gpu_probe{64,32}.expected "== M7 D3D11 caps", RTX 4080 SUPER);
// without them (VITREO_WS8=0) the caps are today's.
#include <gtest/gtest.h>

#include "winapi/graphics/d3d11/d3d11_format_caps.hpp"

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr u32 kNv12 = 103, kP010 = 104, kBgra = 87, kR8 = 61;
constexpr u32 kDecoder = 0x200, kSrv = 0x8, kRtv = 0x20, kUav = 0x80;

d3d11::FormatCapsContext caps(bool on) {
    d3d11::FormatCapsContext c{};
    c.media_decoder = on;
    return c;
}

const char* create(u32 format, u32 bind, u32 misc, u32 array, bool on) {
    d3d11::TextureRuleDesc d{};
    d.width = 176;
    d.height = 144;
    d.mip_levels = 1;
    d.array_size = array;
    d.format = format;
    d.bind_flags = bind;
    d.misc_flags = misc;
    return d3d11::texture_desc_violation(d, caps(on));
}

TEST(MfM7D3D11Caps, CheckFormatSupportNv12P010) {
    for (u32 f : {kNv12, kP010}) {
        const auto off = d3d11::check_format_support(f, caps(false));
        const auto on = d3d11::check_format_support(f, caps(true));
        ASSERT_EQ(on.hr, off.hr);
        // Recorded NV12 0xfa82c320 / P010 0x3a82c320 carry DECODER_OUTPUT;
        // the video-processor bits stay clear (no ID3D11VideoDevice, R6).
        EXPECT_EQ(on.mask, off.mask | d3d11::FORMAT_SUPPORT_DECODER_OUTPUT) << f;
        EXPECT_EQ(on.mask & (d3d11::FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT | d3d11::FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT),
                  off.mask & (d3d11::FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT |
                              d3d11::FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT)) << f;
        EXPECT_EQ(off.mask & d3d11::FORMAT_SUPPORT_DECODER_OUTPUT, 0u) << f;
    }
    EXPECT_EQ(d3d11::check_format_support(kBgra, caps(true)).mask, d3d11::check_format_support(kBgra, caps(false)).mask);
}

TEST(MfM7D3D11Caps, CreateTexture2DWithBindDecoder) {
    for (u32 f : {kNv12, kP010}) {
        EXPECT_EQ(create(f, kDecoder, 0, 1, true), nullptr) << f;
        EXPECT_EQ(create(f, kDecoder | kSrv, 0, 1, true), nullptr) << f;
        EXPECT_EQ(create(f, kDecoder | kUav, 0, 1, true), nullptr) << f;
        EXPECT_EQ(create(f, kDecoder, 0, 2, true), nullptr) << f;
        // "BIND_DECODER array 23 -> 00000000", "BIND_DECODER|SHADER_RESOURCE
        // array 11 -> 00000000"; without DECODER the two-slice limit measured
        // on an adapter without a decoder stays (d3d11_nv12_probe "array 3").
        EXPECT_EQ(create(f, kDecoder, 0, 23, true), nullptr) << f;
        EXPECT_EQ(create(f, kDecoder | kSrv, 0, 11, true), nullptr) << f;
        EXPECT_NE(create(f, kSrv, 0, 3, true), nullptr) << f;
        EXPECT_NE(create(f, kDecoder, 0, 23, false), nullptr) << f;  // kill switch
        EXPECT_NE(create(f, kDecoder | kRtv, 0, 1, true), nullptr) << f;  // recorded 80070057
        EXPECT_NE(create(f, kDecoder, 0, 1, false), nullptr) << f;        // kill switch: today's refusal
    }
    EXPECT_NE(create(kBgra, kDecoder, 0, 1, true), nullptr);
    EXPECT_NE(create(kR8, kDecoder, 0, 1, true), nullptr);
}

}  // namespace
