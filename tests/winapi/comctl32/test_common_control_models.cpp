/// @file test_common_control_models.cpp
/// @brief comctl32 control models against Windows 11 measurements:
/// image lists (tests/oracle_data/imagelist_probe{32,64}.expected), toolbar
/// geometry (comctl_bars_probe{32,64}.expected) and list-view item search
/// (listview_probe{32,64}.expected). x86 and x64 measured identically for
/// these values, so one expectation covers both bitnesses.

#include <gtest/gtest.h>

#include "winapi/ui/comctl32/image_list.hpp"
#include "winapi/user32/messages/control_listview.hpp"
#include "winapi/user32/messages/control_toolbar.hpp"
#include "winapi/user32/messages/control_tab.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

std::string expected_file(const char* name) {
    std::string path = __FILE__;
    path = path.substr(0, path.rfind("/winapi/comctl32/")) + "/oracle_data/" + name;
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool has_line(const std::string& text, const std::string& line) {
    return text.find(line + "\r\n") != std::string::npos || text.find(line + "\n") != std::string::npos;
}

/// A 4x4 image of one colour (RGBA) with column 0 masked.
ImageListImage masked_image(u8 r, u8 g, u8 b) {
    ImageListImage img;
    img.rgba.assign(16 * 4, 0);
    img.mask.assign(16, 0);
    for (int i = 0; i < 16; ++i) {
        const bool masked = (i % 4) == 0;
        img.mask[i] = masked ? 1 : 0;
        img.rgba[i * 4 + 0] = masked ? 0 : r;
        img.rgba[i * 4 + 1] = masked ? 0 : g;
        img.rgba[i * 4 + 2] = masked ? 0 : b;
        img.rgba[i * 4 + 3] = 255;
    }
    return img;
}

} // namespace

// ----------------------------------------------------------------------------
// Image lists
// ----------------------------------------------------------------------------

TEST(ImageListStore, ProbeFileRecordsTheMeasuredResults) {
    for (const char* f : {"imagelist_probe32.expected", "imagelist_probe64.expected"}) {
        const std::string e = expected_file(f);
        ASSERT_FALSE(e.empty()) << f;
        EXPECT_TRUE(has_line(e, "create_cx0 ret=00000000 err=0000dead")) << f;
        EXPECT_TRUE(has_line(e, "count_after_strip ret=00000003 err=0000dead")) << f;
        EXPECT_TRUE(has_line(e, "add_narrow ret=ffffffff err=0000dead")) << f;
        EXPECT_TRUE(has_line(e, "add_5wide ret=00000003 err=0000dead")) << f;
        EXPECT_TRUE(has_line(e, "getimageinfo1 rect=0,4,4,8")) << f;
        EXPECT_TRUE(has_line(e, "replaceicon_oob ret=ffffffff err=0000dead")) << f;
        EXPECT_TRUE(has_line(e, "copy_other ret=00000000 err=0000dead")) << f;
        EXPECT_TRUE(has_line(e, "remove_all_empty ret=00000001 err=0000dead")) << f;
        EXPECT_TRUE(has_line(e, "size=0x8")) << f;
        EXPECT_TRUE(has_line(e, "alpha_bkblack_normal p0=000000 p1=000040 p2=00ff00 ")) << f;
        EXPECT_TRUE(has_line(e, "alpha_drawex_blue_normal p0=ff0000 p1=7f0040 p2=00ff00 ")) << f;
        EXPECT_TRUE(has_line(e, "alphaicon_bkwhite_on_black p0=ffffff p1=7f7fbf p2=00ff00 ")) << f;
    }
}

TEST(ImageListStore, CreateRejectsNonPositiveSizes) {
    ImageListStore store;
    EXPECT_EQ(store.create(0, 4, 0x21, 0, 0), 0u);   // create_cx0
    EXPECT_EQ(store.create(4, -1, 0x21, 0, 0), 0u);  // create_neg
    const u32 h = store.create(4, 4, 0x19, 0, 1);
    EXPECT_NE(h, 0u);
    EXPECT_EQ(store.count(h), 0);
    EXPECT_EQ(store.bk_color(h), ImageListStore::CLR_NONE);  // bk_default
}

TEST(ImageListStore, StripsSplitByImageWidth) {
    ImageListStore store;
    const u32 h = store.create(4, 4, 0x19, 0, 1);
    std::vector<u8> strip(12 * 4 * 4, 0x55), none;
    EXPECT_EQ(store.add_strip(h, 12, 4, strip, none, false), 0);  // addmasked_strip
    EXPECT_EQ(store.count(h), 3);
    std::vector<u8> narrow(3 * 4 * 4, 0);
    EXPECT_EQ(store.add_strip(h, 3, 4, narrow, none, false), -1);  // add_narrow
    EXPECT_EQ(store.count(h), 3);
    std::vector<u8> wide5(5 * 4 * 4, 0);
    EXPECT_EQ(store.add_strip(h, 5, 4, wide5, none, false), 3);  // add_5wide
    EXPECT_EQ(store.count(h), 4);
    EXPECT_EQ(store.add_strip(0, 12, 4, strip, none, false), -1);  // add_nulllist
}

TEST(ImageListStore, RemoveCountCopyOverlayAndIconSize) {
    ImageListStore store;
    const u32 h = store.create(4, 4, 0x19, 0, 1);
    std::vector<u8> strip(20 * 4 * 4, 0), none;
    ASSERT_EQ(store.add_strip(h, 20, 4, strip, none, false), 0);
    EXPECT_TRUE(store.set_overlay(h, 1, 1));     // setoverlay
    EXPECT_FALSE(store.set_overlay(h, 1, 16));   // setoverlay_16
    EXPECT_FALSE(store.set_overlay(h, 1, 0));    // setoverlay_0
    const u32 dup = store.duplicate(h);
    ASSERT_NE(dup, 0u);
    EXPECT_EQ(store.count(dup), 5);
    EXPECT_TRUE(store.copy(dup, 0, dup, 1, 0));   // copy_move
    EXPECT_TRUE(store.copy(dup, 0, dup, 1, 1));   // copy_swap
    EXPECT_FALSE(store.copy(dup, 0, h, 1, 0));    // copy_other
    EXPECT_TRUE(store.set_image_count(dup, 10));  // setcount_grow
    EXPECT_EQ(store.count(dup), 10);
    EXPECT_TRUE(store.set_image_count(dup, 2));   // setcount_shrink
    EXPECT_EQ(store.count(dup), 2);
    EXPECT_TRUE(store.remove(dup, 1));
    EXPECT_EQ(store.count(dup), 1);
    EXPECT_FALSE(store.remove(dup, 5));           // remove_oob
    EXPECT_TRUE(store.remove(dup, -1));
    EXPECT_EQ(store.count(dup), 0);
    EXPECT_TRUE(store.remove(dup, -1));           // remove_all_empty
    EXPECT_TRUE(store.set_icon_size(h, 8, 8));
    EXPECT_EQ(store.count(h), 0);                 // count_after_seticonsize
    EXPECT_TRUE(store.set_icon_size(h, 0, 8));    // seticonsize_zero
    i32 cx = -1, cy = -1;
    EXPECT_TRUE(store.icon_size(h, cx, cy));
    EXPECT_EQ(cx, 0);
    EXPECT_EQ(cy, 8);
    EXPECT_TRUE(store.destroy(dup));
    EXPECT_FALSE(store.destroy(0));               // destroy_null
}

TEST(ImageListStore, SetBkColorReturnsThePreviousColour) {
    ImageListStore store;
    const u32 h = store.create(4, 4, 0x19, 0, 1);
    EXPECT_EQ(store.set_bk_color(h, 0x00030201u), ImageListStore::CLR_NONE);  // setbk
    EXPECT_EQ(store.bk_color(h), 0x00030201u);                                // getbk
    const u32 dup = store.duplicate(h);
    EXPECT_EQ(store.bk_color(dup), 0x00030201u);                              // dup_bk
}

TEST(ImageListStore, ReplaceIconAppendsReplacesAndRejectsOutOfRange) {
    ImageListStore store;
    const u32 h = store.create(4, 4, 0x19, 0, 1);
    std::vector<u8> strip(16 * 4 * 4, 0), none;
    ASSERT_EQ(store.add_strip(h, 16, 4, strip, none, false), 0);
    std::vector<u8> icon(4 * 4 * 4, 0xFF), mask(16, 0);
    EXPECT_EQ(store.replace_icon(h, -1, 4, 4, icon, mask, false), 4);  // replaceicon_append
    EXPECT_EQ(store.replace_icon(h, 0, 4, 4, icon, mask, false), 0);   // replaceicon_at0
    EXPECT_EQ(store.replace_icon(h, 40, 4, 4, icon, mask, false), -1); // replaceicon_oob
    EXPECT_EQ(store.count(h), 5);                                      // count_after_icons
}

TEST(ImageListStore, SystemListsSurviveDestroy) {
    // comctl_bars_probe destroy_syslist / after_destroy.
    ImageListStore store;
    const u32 h = store.create(16, 16, 0x21, 4, 4);
    store.mark_system(h);
    EXPECT_TRUE(store.destroy(h));
    EXPECT_TRUE(store.exists(h));
}

// ILD_* pixels (imagelist_probe draw_*): image 1 is 0x123456 with column 0
// masked, over a 0x808080 destination; GetPixel prints 0x00BBGGRR.
TEST(ImageListCompose, StylesMatchTheMeasuredPixels) {
    const ImageListImage img = masked_image(0x56, 0x34, 0x12);
    auto draw = [&](usize pixel, u32 style, u32 bk, i32 dx, i32 dy) {
        u8 d[4] = {0x80, 0x80, 0x80, 0xFF};
        (void)image_list_compose_pixel(img, pixel, style, bk, 0x00D77800u, dx, dy, d);
        return static_cast<u32>(d[0]) | (static_cast<u32>(d[1]) << 8) | (static_cast<u32>(d[2]) << 16);
    };
    const usize masked = 0, opaque = 5;  // (0,0) and (1,1) of the image
    // draw_normal / draw_transparent: masked 808080, opaque 563412 (BGR).
    EXPECT_EQ(draw(masked, 0x0, ImageListStore::CLR_NONE, 2, 2), 0x808080u);
    EXPECT_EQ(draw(opaque, 0x0, ImageListStore::CLR_NONE, 3, 3), 0x123456u);
    EXPECT_EQ(draw(masked, 0x1, ImageListStore::CLR_NONE, 2, 2), 0x808080u);
    // draw_mask: masked keeps the destination, opaque is black.
    EXPECT_EQ(draw(masked, 0x10, ImageListStore::CLR_NONE, 2, 2), 0x808080u);
    EXPECT_EQ(draw(opaque, 0x10, ImageListStore::CLR_NONE, 3, 3), 0x000000u);
    // draw_image: the masked pixel is the image's (black) colour.
    EXPECT_EQ(draw(masked, 0x20, ImageListStore::CLR_NONE, 2, 2), 0x000000u);
    // draw_blend50 at (3,3) is the highlight colour; draw_blend25 there is not.
    EXPECT_EQ(draw(opaque, 0x4, ImageListStore::CLR_NONE, 3, 3), 0x00D77800u);
    EXPECT_EQ(draw(opaque, 0x2, ImageListStore::CLR_NONE, 3, 3), 0x123456u);
    // draw_normal_bk: masked pixels take the background colour (0x030201);
    // draw_transparent_bk ignores it.
    EXPECT_EQ(draw(masked, 0x0, 0x00030201u, 2, 2), 0x030201u);
    EXPECT_EQ(draw(masked, 0x1, 0x00030201u, 2, 2), 0x808080u);
}

TEST(ImageListCompose, AlphaImagesBlendStraightAlpha) {
    // imagelist_probe alpha_draw_normal over white: alpha 0 leaves white,
    // A=0x80 R=0x80 gives 0xBF7F7F (BGR 7f7fbf), opaque green stays green.
    ImageListImage img;
    img.alpha = true;
    img.rgba = {0, 0, 0, 0, 0x80, 0, 0, 0x80, 0, 0xFF, 0, 0xFF};
    img.mask.assign(3, 0);
    auto draw = [&](usize pixel) {
        u8 d[4] = {0xFF, 0xFF, 0xFF, 0xFF};
        (void)image_list_compose_pixel(img, pixel, 0, ImageListStore::CLR_NONE, 0, 0, 0, d);
        return static_cast<u32>(d[0]) | (static_cast<u32>(d[1]) << 8) | (static_cast<u32>(d[2]) << 16);
    };
    EXPECT_EQ(draw(0), 0xFFFFFFu);
    const u32 half = draw(1);
    EXPECT_NEAR(static_cast<int>(half & 0xFF), 0xBF, 1);
    EXPECT_NEAR(static_cast<int>((half >> 8) & 0xFF), 0x7F, 1);
    EXPECT_EQ(draw(2), 0x00FF00u);
}

TEST(ImageListCompose, AlphaImagesBlendOverTheBackgroundColour) {
    // imagelist_probe alpha_bkblack_normal (white destination, bk black):
    // p0=000000 p1=000040 p2=00ff00; alpha_bkblack_transparent ignores the
    // colour (ffffff 7f7fbf 00ff00); alpha_drawex_blue_normal (rgbBk blue):
    // ff0000 7f0040 00ff00; alphaicon_bkwhite_on_black: ffffff 7f7fbf 00ff00.
    ImageListImage img;
    img.alpha = true;
    img.rgba = {0, 0, 0, 0, 0x80, 0, 0, 0x80, 0, 0xFF, 0, 0xFF};
    img.mask.assign(3, 0);
    auto draw = [&](usize pixel, u32 style, u32 bk, u8 under) {
        u8 d[4] = {under, under, under, 0xFF};
        (void)image_list_compose_pixel(img, pixel, style, bk, 0, 0, 0, d);
        return static_cast<u32>(d[0]) | (static_cast<u32>(d[1]) << 8) | (static_cast<u32>(d[2]) << 16);
    };
    auto near = [](u32 got, u32 want) {
        for (int s = 0; s < 24; s += 8) {
            if (std::abs(static_cast<int>((got >> s) & 0xFF) - static_cast<int>((want >> s) & 0xFF)) > 1) return false;
        }
        return true;
    };
    EXPECT_EQ(draw(0, 0x0, 0x000000u, 0xFF), 0x000000u);
    EXPECT_TRUE(near(draw(1, 0x0, 0x000000u, 0xFF), 0x000040u));
    EXPECT_EQ(draw(2, 0x0, 0x000000u, 0xFF), 0x00FF00u);
    EXPECT_EQ(draw(0, 0x1, 0x000000u, 0xFF), 0xFFFFFFu);
    EXPECT_TRUE(near(draw(1, 0x1, 0x000000u, 0xFF), 0x7F7FBFu));
    EXPECT_EQ(draw(0, 0x0, 0xFF0000u, 0xFF), 0xFF0000u);
    EXPECT_TRUE(near(draw(1, 0x0, 0xFF0000u, 0xFF), 0x7F0040u));
    EXPECT_EQ(draw(0, 0x0, 0xFFFFFFu, 0x00), 0xFFFFFFu);
    EXPECT_TRUE(near(draw(1, 0x0, 0xFFFFFFu, 0x00), 0x7F7FBFu));
}

// ----------------------------------------------------------------------------
// Toolbar geometry
// ----------------------------------------------------------------------------

namespace {
i32 fixed_width(const std::u16string& text, void*) { return static_cast<i32>(text.size()) * 6; }

ToolbarButtonModel text_button(u32 command, std::u16string text, u8 style, i32 image = 0) {
    ToolbarButtonModel b;
    b.command = command;
    b.state = tb::TBSTATE_ENABLED;
    b.style = style;
    b.image = image;
    b.text = std::move(text);
    b.has_text = true;
    return b;
}
} // namespace

TEST(ToolbarLayout, ProbeFileRecordsTheMeasuredGeometry) {
    for (const char* f : {"comctl_bars_probe32.expected", "comctl_bars_probe64.expected"}) {
        const std::string e = expected_file(f);
        ASSERT_FALSE(e.empty()) << f;
        EXPECT_TRUE(has_line(e, "tbex_empty button_size=23x22 count=0 id=77 style=40000001 bitmapflags=00000000")) << f;
        EXPECT_TRUE(has_line(e, "tbex_sizes button_size=47x36 count=0 id=78 style=40000001 bitmapflags=00000000")) << f;
        EXPECT_TRUE(has_line(e, "order1 size=27x24 r_bmp=1 r_btn=1")) << f;
        EXPECT_TRUE(has_line(e, "order5 size=23x22 r_bmp=0 r_btn=1")) << f;
        EXPECT_TRUE(has_line(e, "list padding=7x6")) << f;
        EXPECT_TRUE(has_line(e, "list24 bsize=70x30 bsize-text=35 w0=74/t39 h0=30 w1=70/t35 h1=30 w2=46/t11 h2=30 w3=35/t0 h3=30")) << f;
        EXPECT_TRUE(has_line(e, "tbex_noparent ret=00000000 err=0000057e")) << f;
        EXPECT_TRUE(has_line(e, "sbw class=msctls_statusbar32 text=Ready id=91 style=40000000 parts=1 part0len=5 part0type=0000 at_bottom=1 full_width=1")) << f;
    }
}

TEST(ToolbarLayout, DefaultButtonIsBitmapPlusPadding) {
    // comctl_bars_probe tbex_empty: 23x22 (16x16 bitmap, 7x6 padding).
    ToolbarModel model;
    const auto l = toolbar_layout(model, 0, 600, fixed_width, nullptr);
    EXPECT_EQ(l.base_cx, 23);
    EXPECT_EQ(l.base_cy, 22);
    // tbex_bmp24 / order1: a 24x24 bitmap makes 31x30.
    model.bitmap_cx = model.bitmap_cy = 24;
    const auto l24 = toolbar_layout(model, 0, 600, fixed_width, nullptr);
    EXPECT_EQ(l24.base_cx, 31);
    EXPECT_EQ(l24.base_cy, 30);
}

TEST(ToolbarLayout, ListStyleTextButtonsFollowTheMeasuredRules) {
    // comctl_bars_probe list16 / list24 (TBSTYLE_LIST): base = image + text +
    // 11; autosize image+text = image + text + 15; text-only autosize =
    // text + 11; image-only autosize = image + 11; height = image + 6.
    for (i32 bmp : {16, 24}) {
        ToolbarModel model;
        model.bitmap_cx = model.bitmap_cy = bmp;
        model.text_height = 15;
        model.buttons.push_back(text_button(1, u"Extract", tb::BTNS_AUTOSIZE));
        model.buttons.push_back(text_button(2, u"Extract", 0));
        model.buttons.push_back(text_button(3, u"Extract", tb::BTNS_AUTOSIZE, tb::I_IMAGENONE));
        ToolbarButtonModel image_only;
        image_only.command = 4;
        image_only.state = tb::TBSTATE_ENABLED;
        image_only.style = tb::BTNS_AUTOSIZE;
        model.buttons.push_back(image_only);
        const i32 text = 7 * 6;
        const auto l = toolbar_layout(model, tb::TBSTYLE_LIST, 2000, fixed_width, nullptr);
        EXPECT_EQ(l.base_cx, bmp + text + 11) << bmp;
        EXPECT_EQ(l.base_cy, bmp + 6) << bmp;
        EXPECT_EQ(l.rects[0].right - l.rects[0].left, bmp + text + 15) << bmp;
        EXPECT_EQ(l.rects[1].right - l.rects[1].left, bmp + text + 11) << bmp;
        EXPECT_EQ(l.rects[2].right - l.rects[2].left, text + 11) << bmp;
        EXPECT_EQ(l.rects[3].right - l.rects[3].left, bmp + 11) << bmp;
        // Edge to edge from (0, 0) (list r0.left=0, r1.left==r0.right).
        EXPECT_EQ(l.rects[0].left, 0);
        EXPECT_EQ(l.rects[0].top, 0);
        EXPECT_EQ(l.rects[1].left, l.rects[0].right);
    }
}

TEST(ToolbarLayout, TextBelowImage) {
    // comctl_bars_probe below: base width = text + 7, height = image + text
    // height + 7.
    ToolbarModel model;
    model.bitmap_cx = model.bitmap_cy = 24;
    model.text_height = 15;
    model.buttons.push_back(text_button(1, u"Extract", 0));
    const auto l = toolbar_layout(model, 0, 2000, fixed_width, nullptr);
    EXPECT_EQ(l.base_cx, 7 * 6 + 7);
    EXPECT_EQ(l.base_cy, 24 + 15 + 7);
}

TEST(ToolbarLayout, HiddenButtonsTakeNoSpaceAndWrapStartsANewRow) {
    ToolbarModel model;
    model.buttons.push_back(text_button(1, u"", 0));
    model.buttons[0].has_text = false;
    model.buttons.push_back(model.buttons[0]);
    model.buttons[1].state |= tb::TBSTATE_HIDDEN;
    model.buttons.push_back(model.buttons[0]);
    model.buttons[2].state |= tb::TBSTATE_WRAP;
    model.buttons.push_back(model.buttons[0]);
    const auto l = toolbar_layout(model, 0, 600, fixed_width, nullptr);
    EXPECT_EQ(l.rects[2].left, 23);
    EXPECT_EQ(l.rects[3].top, 22);
    EXPECT_EQ(l.rows, 2);
}

// ----------------------------------------------------------------------------
// List view search
// ----------------------------------------------------------------------------

TEST(ListViewNextItem, MatchesTheMeasuredSearches) {
    // listview_probe: 3 items, all selected, item 0 focused.
    ListViewModel model;
    model.items.resize(3);
    for (auto& it : model.items) it.state = lv::LVIS_SELECTED;
    model.items[0].state |= lv::LVIS_FOCUSED;
    EXPECT_EQ(listview_next_item(model, -1, 0), 0);         // next_all_m1
    EXPECT_EQ(listview_next_item(model, 0, 2), 1);          // next_sel_0
    EXPECT_EQ(listview_next_item(model, -1, 1), 0);         // next_focus
    EXPECT_EQ(listview_next_item(model, 0, 0x200), 1);      // next_below_0
    EXPECT_EQ(listview_next_item(model, 0, 0x100), -1);     // next_above_0
    EXPECT_EQ(listview_next_item(model, -1, 0x100), -1);    // next_above_m1
    EXPECT_EQ(listview_next_item(model, 2, 0), -1);         // next_last
    EXPECT_EQ(listview_next_item(model, 40, 0), -1);        // next_oob
    const std::string e = expected_file("listview_probe64.expected");
    EXPECT_TRUE(has_line(e, "next_above_m1 ret=ffffffff err=0000dead"));
    EXPECT_TRUE(has_line(e, "plain1 len=2 text=C1"));  // never-set subitems are callbacks
}

TEST(ListViewModel, OwnerDataStateIsPerItem) {
    ListViewModel model;
    model.owner_data_flag = true;
    model.owner_data_count = 5;
    model.set_item_state(3, lv::LVIS_SELECTED);
    EXPECT_EQ(model.count(), 5);
    EXPECT_EQ(model.item_state(3), lv::LVIS_SELECTED);
    EXPECT_EQ(model.item_state(2), 0u);
    EXPECT_EQ(model.item_state(9), 0u);
}

// =============================================================================
// SysTabControl32 geometry (tab_control_probe{32,64}.expected, Tahoma -12:
// tmHeight 14, tmAveCharWidth 5; "a" 6, "hello world" 59, "Wx" 18 pixels
// wide, as the probe's w_minus_text relations give them).
// =============================================================================

namespace {
tab::Model three_tabs() {
    tab::Model m;
    for (const char16_t* t : {u"a", u"hello world", u"Wx"}) {
        tab::Item it;
        it.text = t;
        m.items.push_back(it);
    }
    m.selected = m.focused = 0;
    return m;
}
i32 tahoma_width(const std::u16string& t) {
    if (t == u"a") return 6;
    if (t == u"hello world") return 59;
    if (t == u"Wx") return 18;
    return 0;
}
const tab::FontMetrics kTahoma{14, 5};
std::vector<i32> widths(const tab::Model& m) {
    std::vector<i32> out;
    for (const auto& it : m.items) out.push_back(it.width);
    return out;
}
} // namespace

TEST(TabLayout, ProbeFileRecordsTheMeasuredGeometry) {
    for (const char* f : {"tab_control_probe32.expected", "tab_control_probe64.expected"}) {
        const std::string e = expected_file(f);
        ASSERT_FALSE(e.empty()) << f;
        EXPECT_TRUE(has_line(e, "default item1 ok=1 left=44 top=2 w_minus_text=12 w=71 h_minus_font=5 h=19")) << f;
        EXPECT_TRUE(has_line(e, "default rows=1 adjust_false=4,23,-4,-4 adjust_true_back=0,0,0,0 font_h=14 avecw=5")) << f;
        EXPECT_TRUE(has_line(e, "recalc_owner item0 ok=1 left=2 top=2 w_minus_text=56 w=62 h_minus_font=8 h=22")) << f;
        EXPECT_TRUE(has_line(e, "overflow sel11 item11_left=286 item0_left=-495")) << f;
        EXPECT_TRUE(has_line(e, "  parent WM_DRAWITEM wparam=77 type=101 id=77 item=1 action=1 state=0001 from_tab=1 hdc_set=1 rc=42,0,117,26 data=00001001")) << f;
    }
}

TEST(TabLayout, DefaultTabsAreTextPlusPaddingOverTheMinimum) {
    auto m = three_tabs();
    tab::full_recalc(m, 0, kTahoma, tahoma_width);
    EXPECT_EQ(m.default_min, 42);            // "empty setminwidth ret=0000002a"
    EXPECT_EQ(widths(m), (std::vector<i32>{42, 71, 42}));
    EXPECT_EQ(m.row_height, 19);
    tab::arrange(m, 0, 400, 200);
    EXPECT_EQ(m.rows, 1);
    const auto r1 = tab::item_rect(m, 0, 1);
    EXPECT_EQ(r1.left, 44);
    EXPECT_EQ(r1.top, 2);
    EXPECT_EQ(r1.bottom, 21);
    EXPECT_EQ(tab::item_rect(m, 0, 2).left, 115);
    const auto a = tab::adjust_rect(m, 0, false, {0, 0, 400, 200});
    EXPECT_EQ(a.left, 4); EXPECT_EQ(a.top, 23); EXPECT_EQ(a.right, 396); EXPECT_EQ(a.bottom, 196);
    const auto b = tab::adjust_rect(m, 0, true, a);
    EXPECT_EQ(b.left, 0); EXPECT_EQ(b.top, 0); EXPECT_EQ(b.right, 400); EXPECT_EQ(b.bottom, 200);
}

TEST(TabLayout, FullRecalculationFollowsPadding) {
    // "recalc font0 padXxY": minimum 6*avecw + 2*pad.x, height tmHeight + 3 + 2*max(0, pad.y-2).
    struct Case { i32 px, py; std::vector<i32> w; i32 h; };
    for (const Case& c : {Case{0, 0, {30, 59, 30}, 17}, Case{6, 3, {42, 71, 42}, 19}, Case{1, 0, {32, 61, 32}, 17},
                          Case{16, 0, {62, 91, 62}, 17}, Case{11, 0, {52, 81, 52}, 17}, Case{30, 5, {90, 119, 90}, 23}}) {
        auto m = three_tabs();
        m.pad_x = c.px; m.pad_y = c.py;
        tab::full_recalc(m, 0, kTahoma, tahoma_width);
        EXPECT_EQ(widths(m), c.w) << c.px << "x" << c.py;
        EXPECT_EQ(m.row_height, c.h) << c.px << "x" << c.py;
    }
    // Tahoma -24 (tmHeight 29, avecw 11): "recalc font1 pad6x3" min 78, h 34.
    auto big = three_tabs();
    tab::full_recalc(big, 0, {29, 11}, [](const std::u16string& t) { return t == u"a" ? 13 : 115; });
    EXPECT_EQ(big.default_min, 78);
    EXPECT_EQ(big.row_height, 34);
}

TEST(TabLayout, InsertAndResizeKeepTheCachedMinimumAndHeight) {
    // "prepad20x10": padding set before the items exist re-measures widths
    // (6 + 40 = 46) but keeps the minimum (42) and height (19).
    auto m = three_tabs();
    tab::full_recalc(m, 0, kTahoma, tahoma_width);
    m.pad_x = 20; m.pad_y = 10;
    tab::relayout(m, 0, tahoma_width);
    EXPECT_EQ(widths(m), (std::vector<i32>{46, 99, 58}));
    EXPECT_EQ(m.row_height, 19);
    // "relayout_setitem_text": a full recalculation then uses both: min 70, h 33.
    tab::full_recalc(m, 0, kTahoma, tahoma_width);
    EXPECT_EQ(m.default_min, 70);
    EXPECT_EQ(m.row_height, 33);
}

TEST(TabLayout, OwnerDrawnItemSizeAndDrawRects) {
    // "recalc_owner": item size 60x22, padding 16x0 -> 62/91/62 x 22.
    auto m = three_tabs();
    m.item_cx = 60; m.item_cy = 22; m.pad_x = 16; m.pad_y = 0;
    tab::full_recalc(m, tab::TCS_OWNERDRAWFIXED, kTahoma, tahoma_width);
    EXPECT_EQ(widths(m), (std::vector<i32>{62, 91, 62}));
    EXPECT_EQ(m.row_height, 22);
    // "owner60x22" draw order rects with the font's widths 42/71/42.
    auto o = three_tabs();
    o.item_cy = 22;
    tab::full_recalc(o, tab::TCS_OWNERDRAWFIXED, kTahoma, tahoma_width);
    o.selected = 1;
    tab::arrange(o, tab::TCS_OWNERDRAWFIXED, 400, 200);
    const auto d0 = tab::draw_rect(o, 0, 0), d1 = tab::draw_rect(o, 0, 1), d2 = tab::draw_rect(o, 0, 2);
    EXPECT_EQ(d0.left, 4); EXPECT_EQ(d0.top, 2); EXPECT_EQ(d0.right, 42); EXPECT_EQ(d0.bottom, 22);
    EXPECT_EQ(d1.left, 42); EXPECT_EQ(d1.top, 0); EXPECT_EQ(d1.right, 117); EXPECT_EQ(d1.bottom, 26);
    EXPECT_EQ(d2.left, 117); EXPECT_EQ(d2.top, 2); EXPECT_EQ(d2.right, 155); EXPECT_EQ(d2.bottom, 22);
    EXPECT_EQ(tab::adjust_rect(o, 0, false, {0, 0, 400, 200}).top, 26);
}

TEST(TabLayout, FixedWidthButtonsAndImages) {
    auto f = three_tabs();
    tab::full_recalc(f, tab::TCS_FIXEDWIDTH, kTahoma, tahoma_width);
    EXPECT_EQ(widths(f), (std::vector<i32>{96, 96, 96}));  // "fixed w=96"
    auto b = three_tabs();
    tab::full_recalc(b, tab::TCS_BUTTONS, kTahoma, tahoma_width);
    tab::arrange(b, tab::TCS_BUTTONS, 400, 200);
    EXPECT_EQ(tab::item_rect(b, tab::TCS_BUTTONS, 1).left, 47);  // "buttons item1 left=47 top=0 h=22"
    EXPECT_EQ(tab::item_rect(b, tab::TCS_BUTTONS, 1).top, 0);
    EXPECT_EQ(tab::item_rect(b, tab::TCS_BUTTONS, 1).bottom, 22);
    EXPECT_EQ(tab::adjust_rect(b, tab::TCS_BUTTONS, false, {0, 0, 400, 200}).top, 26);
    auto i = three_tabs();
    i.image_cx = 16;
    i.items[1].image = 1;
    tab::full_recalc(i, 0, kTahoma, tahoma_width);
    EXPECT_EQ(widths(i), (std::vector<i32>{42, 93, 42}));  // "image1 item1 w_minus_text=34 w=93"
    tab::remove_image(i, 0);
    EXPECT_EQ(i.items[1].image, 0);
    tab::remove_image(i, 0);
    EXPECT_EQ(i.items[1].image, -1);
}

TEST(TabLayout, HitTestAndOverflowScrolling) {
    auto m = three_tabs();
    tab::full_recalc(m, 0, kTahoma, tahoma_width);
    tab::arrange(m, 0, 400, 200);
    u32 flags = 0;
    EXPECT_EQ(tab::hit_test(m, 0, 60, 10, &flags), 1);
    EXPECT_EQ(flags, tab::TCHT_ONITEM);
    EXPECT_EQ(tab::hit_test(m, 0, 200, 150, &flags), -1);
    EXPECT_EQ(flags, tab::TCHT_NOWHERE);
    // "overflow": 12 tabs of 71 in 400 pixels; selecting the last shows it
    // left of the 36-pixel arrows: item 11 at 286, item 0 at -495.
    tab::Model o;
    for (int k = 0; k < 12; ++k) { tab::Item it; it.text = u"hello world"; o.items.push_back(it); }
    tab::full_recalc(o, 0, kTahoma, tahoma_width);
    tab::arrange(o, 0, 400, 200);
    ASSERT_TRUE(o.arrows);
    // "overflow child=msctls_updown32 ... rect=364,1,400,19 item11_left=783".
    EXPECT_EQ(o.arrow_rect.left, 364); EXPECT_EQ(o.arrow_rect.top, 1);
    EXPECT_EQ(o.arrow_rect.right, 400); EXPECT_EQ(o.arrow_rect.bottom, 19);
    EXPECT_EQ(tab::item_rect(o, 0, 11).left, 783);
    EXPECT_EQ(o.rows, 1);
    o.selected = 11;
    tab::scroll_into_view(o, 0, 11);
    EXPECT_EQ(tab::item_rect(o, 0, 11).left, 286);
    EXPECT_EQ(tab::item_rect(o, 0, 0).left, -495);
    // The arrows cover the tabs under them.
    EXPECT_EQ(tab::hit_test(o, 0, 380, 10, &flags), -1);
    EXPECT_EQ(flags, tab::TCHT_NOWHERE);
}

TEST(TabLayout, MultiLineRowsFillBackwardsStretchAndPutTheSelectionNextToTheDisplayArea) {
    // "multi120" (TCS_MULTILINE, 120 wide, tab 0 selected): rows=2; tab 0
    // alone in the row next to the display area (top 21, stretched to 116);
    // tabs 1 and 2 in the outer row, stretched 71+42 -> 73+43.
    auto m = three_tabs();
    tab::full_recalc(m, tab::TCS_MULTILINE, kTahoma, tahoma_width);
    tab::arrange(m, tab::TCS_MULTILINE, 120, 200);
    EXPECT_EQ(m.rows, 2);
    const auto r0 = tab::item_rect(m, tab::TCS_MULTILINE, 0), r1 = tab::item_rect(m, tab::TCS_MULTILINE, 1),
               r2 = tab::item_rect(m, tab::TCS_MULTILINE, 2);
    EXPECT_EQ(r0.left, 2); EXPECT_EQ(r0.top, 21); EXPECT_EQ(r0.right - r0.left, 116); EXPECT_EQ(r0.bottom, 40);
    EXPECT_EQ(r1.left, 2); EXPECT_EQ(r1.top, 2); EXPECT_EQ(r1.right - r1.left, 73);
    EXPECT_EQ(r2.left, 75); EXPECT_EQ(r2.top, 2); EXPECT_EQ(r2.right - r2.left, 43);
    // "multi120 rows=2 adjust_false=4,42,-4,-4 adjust_true_back=0,0,0,0".
    const auto a = tab::adjust_rect(m, tab::TCS_MULTILINE, false, {0, 0, 120, 200});
    EXPECT_EQ(a.left, 4); EXPECT_EQ(a.top, 42); EXPECT_EQ(a.right, 116); EXPECT_EQ(a.bottom, 196);
    const auto b = tab::adjust_rect(m, tab::TCS_MULTILINE, true, a);
    EXPECT_EQ(b.left, 0); EXPECT_EQ(b.top, 0); EXPECT_EQ(b.right, 120); EXPECT_EQ(b.bottom, 200);
}

TEST(TabLayout, InsertAndDeleteMoveTheSelection) {
    tab::Model m;
    m.items.resize(1);
    tab::note_inserted(m, 0);
    EXPECT_EQ(m.selected, 0);  // "after_insert cursel=0"
    m.items.resize(2);
    tab::note_inserted(m, 0);
    EXPECT_EQ(m.selected, 1);
    m.items.resize(1);
    tab::note_deleted(m, 1);
    EXPECT_EQ(m.selected, -1);  // "after_delete_sel cursel=ffffffff"
}

