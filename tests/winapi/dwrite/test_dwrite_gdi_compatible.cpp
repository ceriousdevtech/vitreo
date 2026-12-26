// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_dwrite_gdi_compatible.cpp
/// @brief IDWriteFontFace1::GetGdiCompatibleGlyphAdvances,
///        GetGdiCompatibleMetrics and IDWriteFont::GetInformationalStrings for
///        Arial against tests/oracle_data/dwrite_gdi_compatible.x64.expected
///        (tools/oracle_probe/dwrite_gdi_compatible_probe.cpp, Windows 11).
///
/// The host's Arial is a different release from Windows' (5.x vs 7.07): its
/// hdmx records cover 11, 12, 13, 15, 16, 24... pixels where Windows' cover
/// more, so the GDI-classic advances are compared at the sizes both fonts
/// record and above the hdmx range, where both scale linearly. Every value
/// compared is Windows'.

#include "dwrite_manager_harness.hpp"

#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#ifndef VITREO_ORACLE_PROBE_DIR
#define VITREO_ORACLE_PROBE_DIR "tests/oracle_data"
#endif

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::dwrite_test;

namespace {

constexpr GuestAddr kScratch = 0x90000;

std::vector<std::string> expected_lines() {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/dwrite_gdi_compatible.x64.expected");
    std::vector<std::string> out;
    std::string line;
    while (std::getline(in, line)) out.push_back(line);
    return out;
}

std::string line_with(const std::vector<std::string>& lines, const std::string& prefix) {
    for (const auto& l : lines)
        if (l.rfind(prefix, 0) == 0) return l;
    return {};
}

std::vector<long> numbers_after(const std::string& line, const std::string& marker) {
    std::vector<long> out;
    std::istringstream in(line.substr(line.find(marker) + marker.size()));
    long v;
    while (in >> v) out.push_back(v);
    return out;
}

long field(const std::string& line, const std::string& name) {
    const usize at = line.find(" " + name + "=");
    return at == std::string::npos ? 0 : std::strtol(line.c_str() + at + name.size() + 2, nullptr, 0);
}

u32 float_bits(float value) {
    u32 bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

class GdiCompatible : public DWriteManagerTest {
protected:
    void SetUp() override {
        DWriteManagerTest::SetUp();
        ASSERT_TRUE(memory.map_region(kScratch, 0x4000, MemoryProtection::ReadWrite).is_ok());
    }

    /// Arial's IDWriteFont and IDWriteFontFace.
    std::pair<GuestAddr, GuestAddr> arial() {
        const GuestAddr factory = create_factory();
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        cpu.gpr.rcx = factory;
        cpu.gpr.rdx = QUERY_OUTPUT_ADDRESS;
        cpu.gpr.r8 = 0;
        manager.impl_GetSystemFontCollection(marshaler);
        const GuestAddr collection = memory.read_u64(QUERY_OUTPUT_ADDRESS).value_or(0);
        const char16_t name[] = u"Arial";
        for (usize i = 0; i < 6; ++i) (void)memory.write_u16(kScratch + i * 2, name[i]);
        cpu.gpr.rcx = collection;
        cpu.gpr.rdx = kScratch;
        cpu.gpr.r8 = kScratch + 0x40;
        cpu.gpr.r9 = kScratch + 0x44;
        manager.impl_FindFamilyName(marshaler);
        EXPECT_EQ(memory.read_u32(kScratch + 0x44).value_or(0), 1u) << "no Arial on this host";
        cpu.gpr.rcx = collection;
        cpu.gpr.rdx = memory.read_u32(kScratch + 0x40).value_or(0);
        cpu.gpr.r8 = QUERY_OUTPUT_ADDRESS;
        manager.impl_GetFontFamily(marshaler);
        const GuestAddr family = memory.read_u64(QUERY_OUTPUT_ADDRESS).value_or(0);
        cpu.gpr.rcx = family;
        cpu.gpr.rdx = 400;
        cpu.gpr.r8 = 5;
        cpu.gpr.r9 = 0;
        (void)memory.write_u64(cpu.gpr.rsp + 0x28, QUERY_OUTPUT_ADDRESS);
        manager.impl_GetFirstMatchingFont(marshaler);
        const GuestAddr font = memory.read_u64(QUERY_OUTPUT_ADDRESS).value_or(0);
        cpu.gpr.rcx = font;
        cpu.gpr.rdx = QUERY_OUTPUT_ADDRESS;
        manager.impl_FontCreateFontFace(marshaler);
        return {font, memory.read_u64(QUERY_OUTPUT_ADDRESS).value_or(0)};
    }

    std::vector<u16> glyphs(GuestAddr face) {
        const u32 cps[8] = {'l', 'H', 'W', 'i', ' ', 'a', 'm', '1'};
        for (usize i = 0; i < 8; ++i) (void)memory.write_u32(kScratch + 0x100 + i * 4, cps[i]);
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        cpu.gpr.rcx = face;
        cpu.gpr.rdx = kScratch + 0x100;
        cpu.gpr.r8 = 8;
        cpu.gpr.r9 = kScratch + 0x200;
        manager.impl_FaceGetGlyphIndices(marshaler);
        std::vector<u16> out;
        for (usize i = 0; i < 8; ++i) out.push_back(memory.read_u16(kScratch + 0x200 + i * 2).value_or(0));
        return out;
    }

    /// The host face's design advance heights for the probe's glyphs.
    std::vector<u32> design_advance_heights(GuestAddr face) {
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        cpu.gpr.rcx = face;
        cpu.gpr.rdx = kScratch + 0x200;
        cpu.gpr.r8 = 8;
        cpu.gpr.r9 = kScratch + 0x800;
        (void)memory.write_u64(cpu.gpr.rsp + 0x28, 0);
        manager.impl_FaceGetDesignGlyphMetrics(marshaler);
        std::vector<u32> out;
        for (usize i = 0; i < 8; ++i) out.push_back(memory.read_u32(kScratch + 0x800 + i * 28 + 16).value_or(0));
        return out;
    }
    /// Windows' design advance heights from the "arial.glyphs" line
    /// (glyph:advance/lsb/rsb/tsb/advanceHeight/...).
    static std::vector<u32> windows_design_advance_heights(const std::string& line) {
        std::vector<u32> out;
        std::istringstream in(line.substr(line.find(' ') + 1));
        std::string item;
        while (in >> item) {
            std::vector<long> parts;
            std::string v;
            std::istringstream fields(item.substr(item.find(':') + 1));
            while (std::getline(fields, v, '/')) parts.push_back(std::strtol(v.c_str(), nullptr, 10));
            out.push_back(parts.size() > 4 ? static_cast<u32>(parts[4]) : 0);
        }
        out.resize(8, 0);
        return out;
    }

    u32 advances(GuestAddr face, float em, float ppd, GuestAddr transform, bool natural, bool sideways, u32 count,
                 GuestAddr out) {
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        cpu.gpr.rcx = face;
        cpu.sse.xmm[1].u32_[0] = float_bits(em);
        cpu.sse.xmm[2].u32_[0] = float_bits(ppd);
        cpu.gpr.r9 = transform;
        (void)memory.write_u64(cpu.gpr.rsp + 0x28, natural ? 1 : 0);
        (void)memory.write_u64(cpu.gpr.rsp + 0x30, sideways ? 1 : 0);
        (void)memory.write_u64(cpu.gpr.rsp + 0x38, count);
        (void)memory.write_u64(cpu.gpr.rsp + 0x40, kScratch + 0x200);
        (void)memory.write_u64(cpu.gpr.rsp + 0x48, out);
        manager.impl_FaceGetGdiCompatibleGlyphAdvances(marshaler);
        return static_cast<u32>(cpu.gpr.rax);
    }

    u32 metrics1(GuestAddr face, float em, float ppd, GuestAddr transform, GuestAddr out) {
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        cpu.gpr.rcx = face;
        cpu.sse.xmm[1].u32_[0] = float_bits(em);
        cpu.sse.xmm[2].u32_[0] = float_bits(ppd);
        cpu.gpr.r9 = transform;
        (void)memory.write_u64(cpu.gpr.rsp + 0x28, out);
        manager.impl_FaceGetGdiCompatibleMetrics1(marshaler);
        return static_cast<u32>(cpu.gpr.rax);
    }
};

TEST_F(GdiCompatible, GlyphAdvancesMatchWindowsWhereBothFontsRecordTheSize) {
    const auto lines = expected_lines();
    ASSERT_FALSE(line_with(lines, "probe=dwrite_gdi_compatible").empty());
    const auto [font, face] = arial();
    ASSERT_NE(face, 0u);
    (void)font;
    (void)glyphs(face);
    const GuestAddr out = kScratch + 0x300;
    usize compared = 0;
    for (const auto& line : lines) {
        if (line.rfind("arial.adv em=", 0) != 0 || line.find(" nat=0 ") == std::string::npos) continue;
        const float em = std::strtof(line.c_str() + 13, nullptr);
        const float ppd = std::strtof(line.c_str() + line.find("ppd=") + 4, nullptr);
        const long ppem = std::lround(static_cast<double>(em) * ppd);
        // Sizes both Arial releases record in hdmx, and sizes past hdmx.
        // (108 pixels is past the host font's hdmx range but hinted on
        // Windows, so only these sizes and 144 are known to agree.)
        if (ppem != 11 && ppem != 12 && ppem != 13 && ppem != 15 && ppem != 16 && ppem != 24 && ppem != 144) continue;
        ASSERT_EQ(advances(face, em, ppd, 0, false, false, 8, out), 0u) << line;
        const auto want = numbers_after(line, "hr=0x00000000 ");
        ASSERT_EQ(want.size(), 8u) << line;
        for (usize i = 0; i < 8; ++i)
            EXPECT_EQ(static_cast<i32>(memory.read_u32(out + i * 4).value_or(0)), want[i]) << line << " glyph " << i;
        ++compared;
    }
    EXPECT_GE(compared, 8u);

    // Transforms: the x scale picks the size; a rotation reports design advances.
    const float scale2[6] = {2, 0, 0, 2, 0, 0}, stretch_y[6] = {1, 0, 0, 2, 0, 0}, stretch_x[6] = {2, 0, 0, 1, 0, 0},
                rotate[6] = {0.7071f, 0.7071f, -0.7071f, 0.7071f, 0, 0};
    const std::pair<const float*, const char*> transforms[] = {
        {scale2, "arial.advT0 nat=0"}, {stretch_y, "arial.advT2 nat=0"}, {stretch_x, "arial.advT3 nat=0"},
        {rotate, "arial.advT4 nat=0"}};
    for (const auto& [m, tag] : transforms) {
        for (usize i = 0; i < 6; ++i) (void)memory.write_u32(kScratch + 0x400 + i * 4, float_bits(m[i]));
        ASSERT_EQ(advances(face, 12, 1, kScratch + 0x400, false, false, 8, out), 0u) << tag;
        const auto want = numbers_after(line_with(lines, tag), "hr=0x00000000 ");
        for (usize i = 0; i < 8; ++i)
            EXPECT_EQ(static_cast<i32>(memory.read_u32(out + i * 4).value_or(0)), want[i]) << tag << " glyph " << i;
    }

    // Sideways: the advance height, rounded the same way, for the glyphs whose
    // design advance height the host font shares with Windows' Arial.
    ASSERT_EQ(advances(face, 12, 1, 0, false, true, 8, out), 0u);
    const auto sideways = numbers_after(line_with(lines, "arial.adv sideways"), "hr=0x00000000 ");
    std::vector<i32> got_sideways;
    for (usize i = 0; i < 8; ++i) got_sideways.push_back(static_cast<i32>(memory.read_u32(out + i * 4).value_or(0)));
    const auto heights = design_advance_heights(face);
    const auto windows_heights = windows_design_advance_heights(line_with(lines, "arial.glyphs"));
    for (usize i = 0; i < 8; ++i) {
        if (heights[i] != windows_heights[i]) continue;
        EXPECT_EQ(got_sideways[i], sideways[i]) << "sideways " << i;
    }

    // Errors and degenerate sizes.
    EXPECT_EQ(advances(face, 0, 1, 0, false, false, 8, out), 0u);
    EXPECT_EQ(memory.read_u32(out).value_or(1), 0u);
    EXPECT_EQ(advances(face, 1e-6f, 1, 0, false, false, 8, out), 0u);
    EXPECT_EQ(memory.read_u32(out).value_or(1), 0u);
    EXPECT_EQ(advances(face, -1, 1, 0, false, false, 8, out),
              static_cast<u32>(field(line_with(lines, "arial.adv em=-1 "), "hr")));
    EXPECT_EQ(advances(face, 12, 0, 0, false, false, 8, out),
              static_cast<u32>(field(line_with(lines, "arial.adv ppd=0 "), "hr")));
    EXPECT_EQ(advances(face, 12, 1, 0, false, false, 0, 0), 0u);
    // A glyph past the font measures glyph 0.
    (void)memory.write_u16(kScratch + 0x200, 0xFFFF);
    ASSERT_EQ(advances(face, 12, 1, 0, false, false, 1, out), 0u);
    EXPECT_EQ(static_cast<i32>(memory.read_u32(out).value_or(0)),
              field(line_with(lines, "arial.adv badglyph"), "a0"));
}

TEST_F(GdiCompatible, MetricsMatchWindows) {
    const auto lines = expected_lines();
    const auto [font, face] = arial();
    ASSERT_NE(face, 0u);
    (void)font;
    const GuestAddr out = kScratch + 0x300;
    const auto read_fields = [&] {
        std::map<std::string, long> f;
        const char* names[] = {"upem", "asc", "desc", "gap", "cap", "x", "ulpos", "ulthick", "sopos", "sothick"};
        for (usize i = 0; i < 10; ++i) {
            const u16 v = memory.read_u16(out + i * 2).value_or(0);
            f[names[i]] = i == 3 || i == 6 || i == 8 ? static_cast<i16>(v) : v;
        }
        return f;
    };
    // The host Arial's design values (GetMetrics1 reads the same fields):
    // only fields whose design value equals Windows' Arial are compared.
    {
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        cpu.gpr.rcx = face;
        cpu.gpr.rdx = out;
        manager.impl_FaceGetMetrics(marshaler);
    }
    const auto design = read_fields();
    const std::string windows_design = line_with(lines, "arial.design");
    std::map<std::string, bool> same;
    for (const auto& [name, value] : design) same[name] = value == field(windows_design, name);
    usize compared = 0;
    for (const auto& line : lines) {
        if (line.rfind("arial.fm1 em=", 0) != 0 || line.find(" upem=") == std::string::npos) continue;
        const float em = std::strtof(line.c_str() + 13, nullptr);
        const float ppd = std::strtof(line.c_str() + line.find("ppd=") + 4, nullptr);
        ASSERT_EQ(metrics1(face, em, ppd, 0, out), 0u) << line;
        const auto got = read_fields();
        for (const auto& [name, value] : got) {
            if (!same[name]) continue;
            EXPECT_EQ(value, field(line, name)) << line << " field " << name;
        }
        ++compared;
    }
    EXPECT_GE(compared, 60u);
    // Non-positive sizes.
    EXPECT_EQ(metrics1(face, 0, 1, 0, out), static_cast<u32>(field(line_with(lines, "arial.fm1 em=0 "), "hr")));
    EXPECT_EQ(metrics1(face, -1, 1, 0, out), static_cast<u32>(field(line_with(lines, "arial.fm1 em=-1 "), "hr")));
}

TEST_F(GdiCompatible, InformationalStringsReadTheNameTable) {
    const auto lines = expected_lines();
    const auto [font, face] = arial();
    ASSERT_NE(font, 0u);
    (void)face;
    // IDs Windows reports absent for Arial and present ones whose text is
    // not release-specific.
    struct Row { u32 id; bool exists; std::u16string value; };
    const Row rows[] = {{0, false, u""}, {11, true, u"Arial"}, {16, true, u"Arial"}, {17, true, u"ArialMT"},
                        {21, false, u""}};
    for (const Row& r : rows) {
        const std::string expected = line_with(lines, "arial.info id=" + std::to_string(r.id) + " ");
        if (!expected.empty()) {
            EXPECT_EQ(field(expected, "exists") != 0, r.exists) << expected;
        }
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        cpu.gpr.rcx = font;
        cpu.gpr.rdx = r.id;
        cpu.gpr.r8 = kScratch + 0x500;
        cpu.gpr.r9 = kScratch + 0x508;
        manager.impl_FontGetInformationalStrings(marshaler);
        ASSERT_EQ(cpu.gpr.rax, 0u) << r.id;
        EXPECT_EQ(memory.read_u32(kScratch + 0x508).value_or(9), r.exists ? 1u : 0u) << r.id;
        const GuestAddr strings = memory.read_u64(kScratch + 0x500).value_or(1);
        if (!r.exists) {
            EXPECT_EQ(strings, 0u) << r.id;
            continue;
        }
        ASSERT_NE(strings, 0u);
        cpu.gpr.rcx = strings;
        cpu.gpr.rdx = 0;
        cpu.gpr.r8 = kScratch + 0x600;
        cpu.gpr.r9 = 64;
        manager.impl_StringsGetString(marshaler);
        ASSERT_EQ(cpu.gpr.rax, 0u);
        std::u16string got;
        for (usize i = 0; i < 64; ++i) {
            const u16 c = memory.read_u16(kScratch + 0x600 + i * 2).value_or(0);
            if (c == 0) break;
            got.push_back(static_cast<char16_t>(c));
        }
        EXPECT_TRUE(got == r.value) << r.id;
    }
}

}  // namespace
