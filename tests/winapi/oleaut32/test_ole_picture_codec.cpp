// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_ole_picture_codec.cpp
/// @brief The OLE standard picture's stream formats against Windows 11:
///        tests/oracle_data/ole_picture_probe.{x64,x86}.expected
///        (tools/oracle_probe/ole_picture_probe.c). The inputs are the
///        probe's own: the embedded images and the same BMP / ICO generators.

#include <gtest/gtest.h>

#include "winapi/com/oleaut32/ole_picture_codec.hpp"

#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "ole_picture_probe_images.h"

using namespace vitreo;
using namespace vitreo::winapi::olepic;

namespace {

std::multimap<std::string, std::string> load(const char* file) {
    std::multimap<std::string, std::string> out;
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + file);
    std::string line;
    while (std::getline(in, line)) {
        const auto sp = line.find(' ');
        if (sp != std::string::npos) out.emplace(line.substr(0, sp), line.substr(sp + 1));
    }
    return out;
}

/// The value of `key=` in a probe line.
std::string field(const std::string& line, const std::string& key) {
    const auto at = line.find(key + "=");
    if (at == std::string::npos) return {};
    const auto end = line.find(' ', at);
    return line.substr(at + key.size() + 1, end == std::string::npos ? std::string::npos : end - at - key.size() - 1);
}

std::vector<u8> unhex(const std::string& s) {
    std::vector<u8> b;
    for (usize i = 0; i + 1 < s.size(); i += 2) b.push_back(static_cast<u8>(std::stoi(s.substr(i, 2), nullptr, 16)));
    return b;
}

// ---- the probe's generators (ole_picture_probe.c make_bmp / make_ico) ----

std::vector<u8> make_bmp(int bpp) {
    const int stride = ((4 * bpp + 31) / 32) * 4;
    const int palette = bpp <= 8 ? (1 << bpp) * 4 : 0;
    const u32 n = static_cast<u32>(14 + 40 + palette + stride * 3);
    std::vector<u8> b(n, 0);
    auto w32 = [&](usize at, u32 v) { std::memcpy(b.data() + at, &v, 4); };
    auto w16 = [&](usize at, u16 v) { std::memcpy(b.data() + at, &v, 2); };
    b[0] = 'B';
    b[1] = 'M';
    w32(2, n);
    w32(10, static_cast<u32>(14 + 40 + palette));
    w32(14, 40);
    w32(18, 4);
    w32(22, 3);
    w16(26, 1);
    w16(28, static_cast<u16>(bpp));
    u8* px = b.data() + 14 + 40 + palette;
    if (bpp == 8) {
        for (int i = 0; i < 256; ++i) {
            b[static_cast<usize>(54 + i * 4)] = static_cast<u8>(i);
            b[static_cast<usize>(54 + i * 4 + 1)] = static_cast<u8>(255 - i);
            b[static_cast<usize>(54 + i * 4 + 2)] = 0x40;
        }
    }
    for (int y = 0; y < 3; ++y)
        for (int x = 0; x < 4; ++x) {
            u8* q = px + (2 - y) * stride;
            if (bpp == 24) { q[x * 3] = 200; q[x * 3 + 1] = static_cast<u8>(y * 80); q[x * 3 + 2] = static_cast<u8>(x * 60); }
            else if (bpp == 32) { q[x * 4] = 200; q[x * 4 + 1] = static_cast<u8>(y * 80); q[x * 4 + 2] = static_cast<u8>(x * 60); q[x * 4 + 3] = 0x7f; }
            else if (bpp == 8) q[x] = static_cast<u8>(x * 16 + y);
        }
    return b;
}

std::vector<u8> make_ico(bool cursor) {
    const int xor_size = 16 * 16 * 4, and_size = 16 * 4;
    std::vector<u8> b(static_cast<usize>(6 + 16 + 40 + xor_size + and_size), 0);
    auto w32 = [&](usize at, u32 v) { std::memcpy(b.data() + at, &v, 4); };
    auto w16 = [&](usize at, u16 v) { std::memcpy(b.data() + at, &v, 2); };
    b[2] = cursor ? 2 : 1;
    b[4] = 1;
    b[6] = 16;
    b[7] = 16;
    w16(10, cursor ? 3 : 1);
    w16(12, cursor ? 5 : 32);
    w32(14, static_cast<u32>(40 + xor_size + and_size));
    w32(18, 22);
    w32(22, 40);
    w32(26, 16);
    w32(30, 32);
    w16(34, 1);
    w16(36, 32);
    for (int i = 0; i < 256; ++i) w32(62 + static_cast<usize>(i) * 4, (i % 16 < 8) ? 0xff0000ffu : 0x8000ff00u);
    return b;
}

std::vector<u8> make_multi_ico() {
    struct { int w, bpp; } im[5] = {{16, 4}, {32, 4}, {16, 32}, {32, 32}, {48, 32}};
    std::vector<u8> f(200000, 0);
    u32 off = 6 + 16 * 5;
    f[2] = 1;
    f[4] = 5;
    for (int i = 0; i < 5; ++i) {
        const int w = im[i].w, bpp = im[i].bpp;
        const int pal = bpp == 4 ? 64 : 0;
        const int xs = ((w * bpp + 31) / 32) * 4, as = ((w + 31) / 32) * 4;
        const u32 size = static_cast<u32>(40 + pal + xs * w + as * w);
        u8* e = f.data() + 6 + 16 * i;
        e[0] = static_cast<u8>(w);
        e[1] = static_cast<u8>(w);
        e[2] = bpp == 4 ? 16 : 0;
        const u16 one = 1, b16 = static_cast<u16>(bpp);
        std::memcpy(e + 4, &one, 2);
        std::memcpy(e + 6, &b16, 2);
        std::memcpy(e + 8, &size, 4);
        std::memcpy(e + 12, &off, 4);
        u8* h = f.data() + off;
        const u32 forty = 40, ww = static_cast<u32>(w), hh = static_cast<u32>(w * 2);
        std::memcpy(h, &forty, 4);
        std::memcpy(h + 4, &ww, 4);
        std::memcpy(h + 8, &hh, 4);
        std::memcpy(h + 12, &one, 2);
        std::memcpy(h + 14, &b16, 2);
        off += size;
    }
    f.resize(off);
    return f;
}

class OlePictureCodecOracle : public ::testing::TestWithParam<const char*> {
protected:
    std::multimap<std::string, std::string> lines;
    /// The probe line for @p tag (the one carrying @p key when several share it).
    struct Lines {
        const std::multimap<std::string, std::string>* all;
        std::string at(const std::string& tag, const char* key = nullptr) const {
            auto [b, e] = all->equal_range(tag);
            for (auto it = b; it != e; ++it)
                if (key == nullptr || it->second.find(std::string(" ") + key + "=") != std::string::npos ||
                    it->second.rfind(std::string(key) + "=", 0) == 0)
                    return it->second;
            ADD_FAILURE() << "no probe line " << tag;
            return {};
        }
    } w{&lines};
    void SetUp() override {
        lines = load(GetParam());
        ASSERT_FALSE(lines.empty());
    }
    /// decode with the probe's request, and the stream position Windows reported.
    void expect_load(const char* tag, const std::vector<u8>& data, u32 expected_hr) {
        SCOPED_TRACE(tag);
        Decoded d;
        usize consumed = 0;
        const u32 hr = decode(data, LoadRequest{}, d, consumed);
        const std::string line = w.at(std::string(tag) + "_load");
        EXPECT_EQ(hr, std::stoul(field(line, "hr"), nullptr, 16));
        EXPECT_EQ(hr, expected_hr);
        EXPECT_EQ(consumed, std::stoul(field(line, "pos")));
    }
    /// The bytes SaveAsFile(fSaveMemCopy=TRUE) wrote for a bitmap picture.
    std::vector<u8> saved(const std::string& tag) { return unhex(field(w.at(tag + "_saveasfile_mem1"), "bytes")); }
};

TEST_P(OlePictureCodecOracle, FormatsPositionsAndErrors) {
    expect_load("load_bmp24", make_bmp(24), kSOk);
    {
        auto b = make_bmp(24);
        b.resize(b.size() + 10, 0);
        expect_load("load_bmp24_trailing", b, kSOk);   // the whole read is consumed
        auto s = make_bmp(24);
        s.resize(20);
        expect_load("load_bmp24_short", s, kEInvalidArg);
    }
    expect_load("load_bmp32", make_bmp(32), kSOk);
    expect_load("load_bmp8", make_bmp(8), kSOk);
    expect_load("load_ico", make_ico(false), kSOk);
    expect_load("load_cur", make_ico(true), kSOk);
    expect_load("load_png", {k_png, k_png + sizeof k_png}, kCtlEInvalidPicture);
    expect_load("load_tif", {k_tif, k_tif + sizeof k_tif}, kCtlEInvalidPicture);
    expect_load("load_jpg", {k_jpg, k_jpg + sizeof k_jpg}, kSOk);
    expect_load("load_grayjpg", {k_grayjpg, k_grayjpg + sizeof k_grayjpg}, kSOk);
    expect_load("load_jpg_truncated", {k_jpg, k_jpg + 100}, kEUnexpected);
    for (const auto& [tag, data] : std::vector<std::pair<std::string, std::vector<u8>>>{
             {"load_gif", {k_gif, k_gif + sizeof k_gif}}, {"load_g2", {k_g2, k_g2 + sizeof k_g2}},
             {"load_g4", {k_g4, k_g4 + sizeof k_g4}}, {"load_g8", {k_g8, k_g8 + sizeof k_g8}},
             {"load_g32", {k_g32, k_g32 + sizeof k_g32}}, {"load_g256", {k_g256, k_g256 + sizeof k_g256}},
             {"load_g87", {k_g87, k_g87 + sizeof k_g87}}, {"load_gtrans", {k_gtrans, k_gtrans + sizeof k_gtrans}},
             {"load_ginter", {k_ginter, k_ginter + sizeof k_ginter}},
             {"load_glocal", {k_glocal, k_glocal + sizeof k_glocal}},
             {"load_ganim", {k_ganim, k_ganim + sizeof k_ganim}}}) {
        expect_load(tag.c_str(), data, kSOk);
    }
    const std::vector<u8> junk = [] { std::vector<u8> j(64, 0); std::memcpy(j.data(), "JUNK", 4); return j; }();
    expect_load("load_junk", junk, kCtlEInvalidPicture);
    expect_load("load_empty", {}, kCtlEInvalidPicture);
}

TEST_P(OlePictureCodecOracle, BitmapSavesMatchWindowsBytes) {
    // BMP (24, 8 bpp) and every GIF depth: the decoded DIB written back as a
    // BMP is what Windows' SaveAsFile wrote (load_*_saveasfile_mem1).
    for (const auto& [tag, data] : std::vector<std::pair<std::string, std::vector<u8>>>{
             {"load_bmp24", make_bmp(24)}, {"load_bmp8", make_bmp(8)},
             {"load_gif", {k_gif, k_gif + sizeof k_gif}}, {"load_g2", {k_g2, k_g2 + sizeof k_g2}},
             {"load_g4", {k_g4, k_g4 + sizeof k_g4}}, {"load_g8", {k_g8, k_g8 + sizeof k_g8}},
             {"load_g32", {k_g32, k_g32 + sizeof k_g32}}, {"load_g256", {k_g256, k_g256 + sizeof k_g256}},
             {"load_g87", {k_g87, k_g87 + sizeof k_g87}}, {"load_gtrans", {k_gtrans, k_gtrans + sizeof k_gtrans}},
             {"load_glocal", {k_glocal, k_glocal + sizeof k_glocal}},
             {"load_ganim", {k_ganim, k_ganim + sizeof k_ganim}}}) {
        SCOPED_TRACE(tag);
        Decoded d;
        usize consumed = 0;
        ASSERT_EQ(decode(data, LoadRequest{}, d, consumed), kSOk);
        ASSERT_EQ(d.type, kPicBitmap);
        const std::string line = w.at(tag + "_bitmap");
        EXPECT_EQ(d.dib.width, std::stoi(field(line, "w")));
        EXPECT_EQ(d.dib.height, std::stoi(field(line, "h")));
        EXPECT_EQ(d.dib.bpp, std::stoi(field(line, "bpp")));
        EXPECT_EQ(encode_bmp_file(d.dib), saved(tag));
        EXPECT_EQ(d.attributes, std::stoul(field(w.at(tag, "attrs"), "attrs")));   // transparency
    }
    // The interlaced GIF follows the GIF specification: its 9th row (pass 1)
    // is indices 0 1 2 3. Windows repeats row 7 there (documented difference).
    Decoded d;
    usize consumed = 0;
    ASSERT_EQ(decode({k_ginter, k_ginter + sizeof k_ginter}, LoadRequest{}, d, consumed), kSOk);
    EXPECT_EQ(d.dib.bits[0], 0x01);   // bottom-up: the first stored row is row 8
    EXPECT_EQ(d.dib.bits[1], 0x23);
}

TEST_P(OlePictureCodecOracle, IconSelectionAndSizes) {
    const auto multi = make_multi_ico();
    const struct { i32 cx, cy; u32 flags; const char* tag; } req[] = {
        {0, 0, kLpDefault, "multi_default"}, {16, 16, kLpDefault, "multi_16"}, {32, 32, kLpDefault, "multi_32"},
        {48, 48, kLpDefault, "multi_48"}, {24, 24, kLpDefault, "multi_24"}, {64, 64, kLpDefault, "multi_64"},
        {16, 16, kLpVgaColor, "multi_16_vga"}, {32, 32, kLpVgaColor, "multi_32_vga"},
        {32, 32, kLpMonochrome, "multi_32_mono"}, {32, 32, kLpColor, "multi_32_color"},
        {0, 0, kLpVgaColor, "multi_default_vga"}, {16, 32, kLpDefault, "multi_16x32"}};
    for (const auto& r : req) {
        SCOPED_TRACE(r.tag);
        LoadRequest lr;
        lr.icon_cx = r.cx;
        lr.icon_cy = r.cy;
        lr.flags = r.flags;
        Decoded d;
        usize consumed = 0;
        ASSERT_EQ(decode(multi, lr, d, consumed), kSOk);
        const std::string line = w.at(r.tag);
        EXPECT_EQ(consumed, std::stoul(field(line, "pos")));   // the chosen image's end
        EXPECT_EQ(d.himetric_x, std::stoi(field(line, "w")));
    }
    Decoded d;
    usize consumed = 0;
    ASSERT_EQ(decode(make_ico(false), LoadRequest{}, d, consumed), kSOk);
    EXPECT_EQ(d.type, kPicIcon);
    EXPECT_EQ(d.attributes, kAttrTransparent);
    EXPECT_EQ(d.himetric_x, 423);   // load_ico w=423
}

TEST_P(OlePictureCodecOracle, MetafilesAndPersistence) {
    // The EMF and placeable WMF bytes Windows saved decode to the sizes it
    // reported; the WMF re-encodes to the same bytes (1440 per inch, checksum).
    {
        const auto emf = saved("load_emf");
        Decoded d;
        usize consumed = 0;
        ASSERT_EQ(decode(emf, LoadRequest{}, d, consumed), kSOk);
        EXPECT_EQ(d.type, kPicEnhMetafile);
        EXPECT_EQ(d.himetric_x, std::stoi(field(w.at("load_emf", "w"), "w")));
        EXPECT_EQ(d.himetric_y, std::stoi(field(w.at("load_emf", "h"), "h")));
        EXPECT_EQ(d.attributes, kAttrScalable | kAttrTransparent);
        EXPECT_EQ(consumed, emf.size());
    }
    {
        const auto wmf = saved("load_wmf_placeable");
        Decoded d;
        usize consumed = 0;
        ASSERT_EQ(decode(wmf, LoadRequest{}, d, consumed), kSOk);
        EXPECT_EQ(d.type, kPicMetafile);
        EXPECT_EQ(d.himetric_x, std::stoi(field(w.at("load_wmf_placeable", "w"), "w")));
        EXPECT_EQ(d.himetric_y, std::stoi(field(w.at("load_wmf_placeable", "h"), "h")));
        EXPECT_EQ(encode_placeable_wmf(d.wmf_ext_x, d.wmf_ext_y, d.wmf), wmf);
        // A plain METAHEADER (no placeable header) is E_FAIL.
        std::vector<u8> plain(wmf.begin() + 22, wmf.end());
        Decoded p;
        EXPECT_EQ(decode(plain, LoadRequest{}, p, consumed), kEFail);
        EXPECT_EQ(consumed, plain.size());
        // PICTDESC extents are 1440ths of an inch (cpi_wmf: 1058 -> 1866).
        EXPECT_EQ(mul_div(1058, 2540, 1440), std::stoi(field(w.at("cpi_wmf", "w"), "w")));
        // ... and save as a placeable WMF at 1440 per inch: Windows' header
        // for that picture (cpi_wmf_saveasfile_mem1) is ours byte for byte.
        const auto header = encode_placeable_wmf(1058, 529, {});
        const auto win = saved("cpi_wmf");
        ASSERT_GE(win.size(), 22u);
        EXPECT_EQ(header, std::vector<u8>(win.begin(), win.begin() + 22));
    }
    // IPersistStream framing: "lt\0\0", length, the SaveAsFile bytes.
    EXPECT_EQ(frame_persisted(saved("load_bmp24")), unhex(field(w.at("load_bmp24_ps_save"), "bytes")));
    EXPECT_EQ(frame_persisted({}), unhex(field(w.at("cpi_null_ps_save"), "bytes")));
    {
        Decoded d;
        usize consumed = 0;
        const auto framed = frame_persisted(saved("load_bmp24"));
        ASSERT_EQ(decode(framed, LoadRequest{}, d, consumed), kSOk);
        EXPECT_EQ(consumed, framed.size());   // load_bmp24_ps_reload pos=98
        EXPECT_EQ(d.type, kPicBitmap);
        Decoded empty;
        ASSERT_EQ(decode(frame_persisted({}), LoadRequest{}, empty, consumed), kSOk);
        EXPECT_EQ(empty.type, kPicNone);
        EXPECT_EQ(consumed, 8u);
    }
}

TEST_P(OlePictureCodecOracle, HimetricAndIconEncoding) {
    // pixels * 2540 / 96, rounded (load_bmp24 106x79, cpi_mono 132x185,
    // load_ico 423, path_https 2434x635).
    EXPECT_EQ(himetric_from_pixels(4, 96), 106);
    EXPECT_EQ(himetric_from_pixels(3, 96), 79);
    EXPECT_EQ(himetric_from_pixels(5, 96), 132);
    EXPECT_EQ(himetric_from_pixels(7, 96), 185);
    EXPECT_EQ(himetric_from_pixels(16, 96), 423);
    EXPECT_EQ(himetric_from_pixels(92, 96), 2434);
    EXPECT_EQ(himetric_from_pixels(24, 96), 635);
    // The saved 16-colour icon: same directory, header, VGA palette and XOR
    // pixels as Windows' (cpi_icon_saveasfile_mem1); Windows' entry size and
    // trailing bytes differ (documented).
    std::vector<u32> px(256);
    for (int i = 0; i < 256; ++i) px[static_cast<usize>(i)] = (i % 16 < 8) ? 0x0000FFu : 0x00FF00u;
    const std::vector<u8> mask(64, 0);
    const auto mine = encode_vga_icon(16, 16, px, mask);
    const auto win = saved("cpi_icon");
    ASSERT_GE(win.size(), 62u + 64u + 128u);
    EXPECT_TRUE(std::equal(mine.begin(), mine.begin() + 14, win.begin()));          // dir + entry up to size
    EXPECT_TRUE(std::equal(mine.begin() + 18, mine.begin() + 62 + 64 + 128, win.begin() + 18));   // header, palette, XOR
    EXPECT_EQ(nearest_vga_index(0x0000FF), 12);
    EXPECT_EQ(nearest_vga_index(0x00FF00), 10);
}

INSTANTIATE_TEST_SUITE_P(Bitness, OlePictureCodecOracle,
                         ::testing::Values("ole_picture_probe.x64.expected", "ole_picture_probe.x86.expected"),
                         [](const auto& info) {
                             return std::string(info.param).find("x86") != std::string::npos ? "x86" : "x64";
                         });

}  // namespace
