/// @file test_dxgi_format_traits.cpp
/// @brief Shared DXGI_FORMAT predicates against Windows measurements.
///
/// Plane counts are the `planes=` column of
/// tests/oracle_data/d3d12_a41_format_sweep_probe.winoracle-gpu.expected.
/// Depth-stencil capability is bit 0x10000 (D3D11_FORMAT_SUPPORT_DEPTH_STENCIL)
/// of the `support=` column of
/// tests/oracle_data/d3d11_depth_format_support_probe.expected. Format numbers
/// are the DXGI_FORMAT enumeration on Learn.

#include <gtest/gtest.h>
#include <winapi/graphics/common/dxgi_format_traits.hpp>

using namespace vitreo;
using namespace vitreo::winapi;

TEST(DxgiFormatTraits, PlaneCountMatchesFormatSweep) {
    for (u32 f : {19u, 20u, 21u, 22u, 44u, 45u, 46u, 47u, 103u, 104u, 105u, 110u}) {
        EXPECT_EQ(dxgi_plane_count(f), 2u) << f;
    }
    for (u32 f : {0u, 1u, 40u, 55u, 71u, 191u}) EXPECT_EQ(dxgi_plane_count(f), 1u) << f;
    EXPECT_EQ(dxgi_plane_count(0xFFFFu), 0u);
}

TEST(DxgiFormatTraits, DepthStencilCapableMatchesCheckFormatSupport) {
    for (u32 f : {20u, 40u, 45u, 55u}) EXPECT_TRUE(dxgi_dsv_capable(f)) << f;
    for (u32 f : {19u, 21u, 22u, 28u, 39u, 41u, 44u, 46u, 47u, 53u, 56u}) {
        EXPECT_FALSE(dxgi_dsv_capable(f)) << f;
    }
    EXPECT_FALSE(dxgi_dsv_capable(0xFFFFu));
}

TEST(DxgiFormatTraits, BlockCompressedIsBc1ThroughBc7) {
    for (u32 f : {70u, 71u, 84u, 94u, 99u}) EXPECT_TRUE(dxgi_block_compressed(f)) << f;
    for (u32 f : {69u, 85u, 93u, 100u}) EXPECT_FALSE(dxgi_block_compressed(f)) << f;
}

TEST(DxgiFormatTraits, UnormSrgbTypelessFamiliesHaveNoOtherMember) {
    // dxgiformat.h: B8G8R8A8 is 87, 90, 91 and B8G8R8X8 is 88, 92, 93.
    for (u32 f = 0; f < 200; ++f) {
        EXPECT_EQ(dxgi_typeless_unorm_srgb(f), f == 90u || f == 92u) << f;
    }
    for (const auto& [typeless, unorm, srgb] :
         {std::array<u32, 3>{90, 87, 91}, std::array<u32, 3>{92, 88, 93}}) {
        const auto* family = dxgi_typeless_family(typeless);
        ASSERT_NE(family, nullptr);
        EXPECT_EQ(family->typed_count, 2u);
        EXPECT_EQ(family->typed[0], unorm);
        EXPECT_EQ(family->typed[1], srgb);
    }
}

TEST(DxgiFormatTraits, PackedDepthStencilIsTheTwoPlaneDepthFamilies) {
    for (u32 f = 0; f < 192; ++f) {
        const bool expected = (f >= 19 && f <= 22) || (f >= 44 && f <= 47);
        EXPECT_EQ(dxgi_packed_depth_stencil(f), expected) << f;
    }
}

TEST(DxgiFormatTraits, DepthTypelessIsTheParentOfEachDsvFormat) {
    for (u32 f = 0; f < 192; ++f) {
        const bool expected = f == 19 || f == 39 || f == 44 || f == 53;
        EXPECT_EQ(dxgi_depth_typeless(f), expected) << f;
    }
}

TEST(DxgiFormatTraits, StencilOnlyViewsSelectThePackedStencilPlane) {
    for (u32 f = 0; f < 192; ++f) {
        EXPECT_EQ(dxgi_stencil_only_view(f), f == 22 || f == 47) << f;
        EXPECT_EQ(dxgi_d24_family(f), f >= 44 && f <= 47) << f;
    }
}

TEST(DxgiFormatTraits, UintColorComponentsFollowDxgiEncoding) {
    for (const auto [format, channels, bytes] : {std::array{3u, 4u, 4u},
                                                std::array{7u, 3u, 4u},
                                                std::array{12u, 4u, 2u},
                                                std::array{17u, 2u, 4u},
                                                std::array{25u, 4u, 0u},
                                                std::array{30u, 4u, 1u},
                                                std::array{36u, 2u, 2u},
                                                std::array{42u, 1u, 4u},
                                                std::array{50u, 2u, 1u},
                                                std::array{57u, 1u, 2u},
                                                std::array{62u, 1u, 1u}}) {
        const DxgiUintColorLayout layout = dxgi_uint_color_layout(format);
        EXPECT_EQ(layout.channels, channels) << format;
        EXPECT_EQ(layout.component_bytes, bytes) << format;
    }
    for (u32 format : {19u, 20u, 22u, 28u, 39u, 41u, 43u, 47u, 65u, 103u}) {
        EXPECT_EQ(dxgi_uint_color_layout(format).channels, 0u) << format;
    }
}
