// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_dwrite_cleartype.cpp
/// @brief DWRITE_TEXTURE_CLEARTYPE_3x1 textures against
///        tests/oracle_data/dwrite_alpha_texture.x64.expected
///        (tools/oracle_probe/dwrite_alpha_texture_probe.cpp, Windows 11):
///        Arial 'l' and 'H' at 12 DIPs, NATURAL_SYMMETRIC, ClearType.
///        The bounds are Windows' exactly. The bytes come from the same
///        three-subpixel box filter, but Windows' coverage is TrueType-hinted
///        (the 'l' stem is 3.5 subpixels wide there, 3.16 in the outline), so
///        the glyph's total ink is compared with a tolerance instead of byte for
///        byte, and the right edge may sit one pixel out where hinting snaps
///        it inward.

#include <gtest/gtest.h>

#include "winapi/graphics/dwrite/font_backend.hpp"

#include <fstream>
#include <map>
#include <string>
#include <vector>

#ifndef VITREO_ORACLE_PROBE_DIR
#define VITREO_ORACLE_PROBE_DIR "tests/oracle_data"
#endif

using namespace vitreo::winapi;

namespace {

std::map<std::string, std::string> expected() {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/dwrite_alpha_texture.x64.expected");
    std::map<std::string, std::string> out;
    std::string line;
    while (std::getline(in, line)) {
        const auto space = line.find(' ');
        if (space != std::string::npos) out[line.substr(0, space)] = line.substr(space + 1);
    }
    return out;
}

void check(const char* tag, std::uint16_t glyph) {
    const auto lines = expected();
    const std::string prefix = std::string(tag);
    ASSERT_TRUE(lines.count(prefix + ".bounds1")) << prefix;
    const std::string bounds = lines.at(prefix + ".bounds1");
    int l = 0, t = 0, r = 0, b = 0;
    ASSERT_EQ(std::sscanf(bounds.c_str() + bounds.find("rect=") + 5, "%d,%d,%d,%d", &l, &t, &r, &b), 4);
    auto font = dwrite::match_system_font(u"Arial", 400, 5, 0);
    ASSERT_TRUE(font.has_value());
    dwrite::GlyphRunRasterParams params{};
    params.font = *font;
    params.font_em_size = 12;
    params.glyph_indices = {glyph};
    params.glyph_advances = {0};
    const auto texture = dwrite::rasterize_glyph_run_cleartype(params);
    ASSERT_TRUE(texture.has_value());
    // Top, bottom and left are where the outline puts them on both. The right
    // edge of a hinted glyph moves to the pixel grid ('H': 7.7 px unhinted,
    // snapped inside 8 on Windows), so it may sit one pixel further out.
    EXPECT_EQ(texture->left, l) << tag;
    EXPECT_EQ(texture->top, t) << tag;
    EXPECT_EQ(texture->bottom, b) << tag;
    EXPECT_GE(texture->right, r) << tag;
    EXPECT_LE(texture->right, r + 1) << tag;
    const int width = texture->right - texture->left;
    ASSERT_EQ(texture->alpha.size(), static_cast<size_t>(width * 3 * (b - t))) << tag;
    long want_total = 0, got_total = 0;
    for (int y = 0; y < b - t; ++y) {
        char key[64];
        std::snprintf(key, sizeof key, "%s.row1.%02d", tag, y);
        ASSERT_TRUE(lines.count(key)) << key;
        const std::string& hex = lines.at(key);
        ASSERT_EQ(hex.size(), static_cast<size_t>((r - l) * 3 * 2)) << key;
        for (size_t i = 0; i < hex.size(); i += 2) want_total += std::stoi(hex.substr(i, 2), nullptr, 16);
        int row_sum = 0;
        for (int i = 0; i < width * 3; ++i) row_sum += texture->alpha[static_cast<size_t>(y * width * 3 + i)];
        got_total += row_sum;
        EXPECT_GT(row_sum, 0) << key;  // every row of the box carries ink
        // A 1/3,1/3,1/3 filter of coverage: the first and last subpixel of a
        // row are each one third of a single subpixel's coverage at most.
        EXPECT_LE(texture->alpha[static_cast<size_t>(y * width * 3)], 0x55) << key;
        EXPECT_LE(texture->alpha[static_cast<size_t>(y * width * 3 + width * 3 - 1)], 0x55) << key;
    }
    // The glyph's ink (sum of subpixel coverage) agrees within 15%: hinting
    // moves stems to the grid but keeps their weight.
    EXPECT_NEAR(static_cast<double>(got_total), static_cast<double>(want_total), want_total * 0.15) << tag;
}

}  // namespace

TEST(DWriteClearType, LowercaseLMatchesWindows) { check("l.v2.natsym.aa0", 79); }
TEST(DWriteClearType, CapitalHMatchesWindows) { check("H.v2.natsym.aa0", 43); }
