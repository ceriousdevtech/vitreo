// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_dwrite_font_matching.cpp
/// @brief Segoe UI weight/style matching and the system collection's Segoe UI
///        family against tests/oracle_data/font_matching.x64.expected
///        (tools/oracle_probe/font_matching_probe.cpp, Windows 11):
///        IDWriteFontFamily::GetFirstMatchingFont for weights 100..950 and
///        upright/italic, and the family's face list. On the host the faces
///        are instances of the system UI font, so the weight each face draws
///        with (its wght axis value) must be the Windows face's weight.

#include <gtest/gtest.h>

#include "winapi/graphics/dwrite/font_backend.hpp"

#include <fstream>
#include <set>
#include <string>
#include <vector>

#ifndef VITREO_ORACLE_PROBE_DIR
#define VITREO_ORACLE_PROBE_DIR "tests/oracle_data"
#endif

using namespace vitreo::winapi;

namespace {

struct Expected {
    unsigned want_weight;
    unsigned want_style;
    unsigned got_weight;
    unsigned got_style;
};

// The first family block ("family 'Segoe UI' exists=1") up to the next family.
std::vector<std::string> segoe_block() {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/font_matching.x64.expected");
    std::vector<std::string> out;
    std::string line;
    bool in_block = false;
    while (std::getline(in, line)) {
        if (line.rfind("family ", 0) == 0) {
            if (in_block) break;
            in_block = line == "family 'Segoe UI' exists=1";
            continue;
        }
        if (in_block) out.push_back(line);
    }
    return out;
}

float axis_value(const dwrite::MatchedFont& font, std::uint32_t tag) {
    for (const auto& [t, v] : font.axis_values) {
        if (t == tag) return v;
    }
    return -1;
}

constexpr std::uint32_t kWght = 0x74686777;  // DWRITE_FONT_AXIS_TAG_WEIGHT

}  // namespace

TEST(DWriteFontMatching, SegoeUiFirstMatchingFontFollowsWindows) {
    const auto block = segoe_block();
    ASSERT_FALSE(block.empty());
    int checked = 0;
    for (const auto& line : block) {
        Expected e{};
        if (std::sscanf(line.c_str(), "  match w=%u style=%u -> w=%u s=%*u st=%u",
                        &e.want_weight, &e.want_style, &e.got_weight, &e.got_style) != 4) {
            continue;
        }
        const auto font = dwrite::match_system_font(u"Segoe UI", e.want_weight, 5, e.want_style);
        ASSERT_TRUE(font.has_value()) << line;
        EXPECT_EQ(font->weight, e.got_weight) << line;
        EXPECT_EQ(font->style, e.got_style) << line;
        if (font->system_ui_font) {
            // A substituted face draws at its own weight, never the host
            // font's default instance (the thin-text defect).
            EXPECT_EQ(axis_value(*font, kWght), static_cast<float>(e.got_weight)) << line;
        }
        ++checked;
    }
    EXPECT_GE(checked, 30);
}

// The substitute faces are worked out once and handed out under whatever
// spelling was asked for; no caller's name may stay with the next one.
TEST(DWriteFontMatching, SegoeUiFacesAnswerToTheNameAskedFor) {
    const auto first = dwrite::enumerate_system_family_fonts(u"Segoe UI");
    const auto lower = dwrite::enumerate_system_family_fonts(u"segoe ui");
    const auto again = dwrite::enumerate_system_family_fonts(u"Segoe UI");
    ASSERT_FALSE(first.empty());
    ASSERT_EQ(first.size(), lower.size());
    ASSERT_EQ(first.size(), again.size());
    if (dwrite::enumerate_installed_family_fonts(u"Segoe UI").empty()) {
        for (std::size_t i = 0; i < first.size(); ++i) {
            EXPECT_EQ(first[i].family_name, u"Segoe UI");
            EXPECT_EQ(lower[i].family_name, u"segoe ui");
        }
    }
    for (std::size_t i = 0; i < first.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(again[i].family_name, first[i].family_name);
        EXPECT_FALSE(first[i].face_name.empty());
        EXPECT_FALSE(first[i].postscript_name.empty());
        EXPECT_FALSE(first[i].source_path.empty());
        EXPECT_EQ(again[i].face_name, first[i].face_name);
        EXPECT_EQ(again[i].weight, first[i].weight);
        EXPECT_EQ(again[i].style, first[i].style);
        EXPECT_EQ(again[i].axis_values, first[i].axis_values);
        EXPECT_EQ(again[i].metrics.ascent, first[i].metrics.ascent);
    }
}

TEST(DWriteFontMatching, SegoeUiFamilyListsWindowsWeights) {
    std::set<std::pair<unsigned, unsigned>> want;
    for (const auto& line : segoe_block()) {
        unsigned w = 0, st = 0, sims = 0;
        if (std::sscanf(line.c_str(), "  font[%*u] w=%u s=%*u st=%u face='%*[^']' sims=%u",
                        &w, &st, &sims) == 3 && sims == 0) {
            want.insert({w, st});
        }
    }
    ASSERT_FALSE(want.empty());
    std::set<std::pair<unsigned, unsigned>> got;
    for (const auto& font : dwrite::enumerate_system_family_fonts(u"Segoe UI")) {
        got.insert({font.weight, font.style});
    }
    // Every face Windows ships (simulated obliques aside) is present.
    for (const auto& face : want) {
        EXPECT_TRUE(got.count(face)) << "weight " << face.first << " style " << face.second;
    }
}
