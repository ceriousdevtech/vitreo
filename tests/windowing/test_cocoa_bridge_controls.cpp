/// @file test_cocoa_bridge_controls.cpp
/// @brief Tests for CocoaBridge common-control state: tab, combo, status bar and toolbar (WINDOW-003)

#include "cocoa_bridge_test_fixture.hpp"

TEST_F(CocoaBridgeTest, TabControlIsAnInputOwningPixelView) {
    // SysTabControl32's class procedure paints the tabs in GDI and takes its
    // own mouse input (control_tab.cpp): a click on the control is the tab
    // control's WM_LBUTTONDOWN, not a native view's.
    WindowData parent;
    parent.handle = 20;
    parent.rect = {0, 0, 400, 360};
    parent.client_rect = {0, 0, 400, 360};
    ASSERT_TRUE(bridge.create_window(20, parent).is_ok());

    WindowData tabs;
    tabs.handle = 21;
    tabs.parent = 20;
    tabs.rect = {3, 3, 397, 347};
    tabs.client_rect = {0, 0, 394, 344};
    tabs.visible = true;
    bridge.add_child_view(20, 21, tabs, 0, L"SysTabControl32", L"");
    EXPECT_TRUE(bridge.has_control_view(21));
    EXPECT_EQ(bridge.resolve_client_mouse_target(20, 50, 12), 21u);
    EXPECT_EQ(bridge.resolve_client_mouse_target(20, 200, 200), 21u);

    // A page parented to the tab control is an ordinary child view.
    WindowData page;
    page.handle = 22;
    page.parent = 21;
    page.rect = {4, 30, 390, 340};
    page.client_rect = {0, 0, 386, 310};
    page.visible = true;
    bridge.add_container_view(21, 22, page);
    bridge.set_visible(22, true);
    EXPECT_EQ(bridge.resolve_client_mouse_target(20, 50, 12), 21u);
}

TEST_F(CocoaBridgeTest, TabContentAreaPassesHitsToSiblingPixelView) {
    // Notepad++ DocTab: SysTabControl32 covers the client; Scintilla is a
    // sibling in the display area. Content hits must reach Scintilla.
    WindowData parent;
    parent.handle = 110;
    parent.rect = {0, 0, 400, 300};
    parent.client_rect = parent.rect;
    ASSERT_TRUE(bridge.create_window(110, parent).is_ok());

    WindowData editor;
    editor.handle = 111;
    editor.parent = 110;
    editor.rect = {2, 26, 398, 298};
    editor.client_rect = {0, 0, 396, 272};
    editor.visible = true;
    editor.wndproc = 0x401000;
    bridge.add_child_view(110, 111, editor, 0, L"Scintilla", L"");

    WindowData tabs;
    tabs.handle = 112;
    tabs.parent = 110;
    tabs.rect = {0, 0, 400, 300};
    tabs.client_rect = tabs.rect;
    tabs.visible = true;
    bridge.add_child_view(110, 112, tabs, 0, L"SysTabControl32", L"");

    // Mid-editor (below the tab strip) → Scintilla sibling, which is above
    // the tab control in the Win32 z-order; the tab row → the tab control.
    EXPECT_EQ(bridge.resolve_client_mouse_target(110, 200, 150), 111u);
    EXPECT_EQ(bridge.resolve_client_mouse_target(110, 40, 10), 112u);
}

TEST_F(CocoaBridgeTest, EditableComboPreservesEditTextAndListData) {
    WindowData parent;
    parent.handle = 20;
    parent.rect = {0, 0, 400, 360};
    parent.client_rect = parent.rect;
    ASSERT_TRUE(bridge.create_window(20, parent).is_ok());
    WindowData combo;
    combo.handle = 21;
    combo.parent = 20;
    combo.style = WS::CHILD | WS::VISIBLE | 2; // CBS_DROPDOWN
    combo.rect = {0, 0, 200, 100};
    combo.client_rect = combo.rect;
    bridge.add_child_view(20, 21, combo, 0x0085, L"", L"");
    EXPECT_EQ(bridge.combo_add_item(21, L"first"), 0);
    EXPECT_EQ(bridge.combo_add_item(21, L"second"), 1);
    EXPECT_TRUE(bridge.combo_set_item_data(21, 1, 0x123456789ull));
    EXPECT_EQ(bridge.combo_add_item(21, L"inserted", 0), 0);
    bool ok = false;
    EXPECT_EQ(bridge.combo_get_item_data(21, 2, &ok), 0x123456789ull);
    EXPECT_TRUE(ok);
    EXPECT_EQ(bridge.combo_set_cur_sel(21, 2), 2);
    EXPECT_EQ(bridge.get_control_text(21), L"second");
    EXPECT_TRUE(bridge.set_control_text(21, L"typed query"));
    EXPECT_EQ(bridge.get_control_text(21), L"typed query");
    EXPECT_EQ(bridge.combo_get_item_text(21, 2), L"second");
    EXPECT_TRUE(bridge.combo_reset_content(21));
    EXPECT_EQ(bridge.combo_get_count(21), 0);
    EXPECT_EQ(bridge.get_control_text(21), L"");
}

// Win32 child positions are relative to the parent's client top-left, and
// resizing a window never moves its children. A guest-drawn page is an
// unflipped (Y-up) view, so its children's Cocoa origins are bottom-relative;
// growing the page must shift them or they slide down by the delta (Inno
// Setup's scaled wizard drew its MainPanel header ~74 px low).
TEST_F(CocoaBridgeTest, ChildKeepsWin32TopOffsetWhenUnflippedParentGrows) {
    WindowData parent;
    parent.handle = 30;
    parent.rect = {0, 0, 400, 400};
    parent.client_rect = parent.rect;
    ASSERT_TRUE(bridge.create_window(30, parent).is_ok());

    WindowData page;
    page.handle = 31;
    page.parent = 30;
    page.rect = {0, 0, 300, 200};
    page.client_rect = {0, 0, 300, 200};
    page.visible = true;
    page.wndproc = 0x401000;
    bridge.add_child_view(30, 31, page, 0, L"TNewNotebookPage", L"");

    WindowData panel;
    panel.handle = 32;
    panel.parent = 31;
    panel.rect = {0, 10, 300, 60};
    panel.client_rect = {0, 0, 300, 50};
    panel.visible = true;
    panel.wndproc = 0x401000;
    bridge.add_child_view(31, 32, panel, 0, L"TPanel", L"");

    i32 x = 0, y = 0, w = 0, h = 0;
    ASSERT_TRUE(bridge.control_view_frame(32, x, y, w, h));
    // Unflipped page: origin.y = page_h - top - h.
    ASSERT_EQ(y, 200 - 10 - 50);

    ASSERT_TRUE(bridge.set_control_frame(31, Rect{0, 0, 360, 260}));
    ASSERT_TRUE(bridge.control_view_frame(32, x, y, w, h));
    EXPECT_EQ(x, 0);
    EXPECT_EQ(y, 260 - 10 - 50);  // still 10 px below the page's top edge
    EXPECT_EQ(w, 300);
    EXPECT_EQ(h, 50);
}

// BS_3STATE / BS_AUTO3STATE are checkboxes with BST_INDETERMINATE (Learn:
// Button Styles); VCL's TCheckBox is BS_3STATE. They used to fall through to a
// push button.
TEST_F(CocoaBridgeTest, ThreeStateButtonIsCheckboxWithIndeterminate) {
    WindowData parent;
    parent.handle = 40;
    parent.rect = {0, 0, 300, 100};
    parent.client_rect = parent.rect;
    ASSERT_TRUE(bridge.create_window(40, parent).is_ok());
    for (const u32 type : {0x05u, 0x06u}) {
        WindowData box;
        box.handle = 41;
        box.parent = 40;
        box.style = WS::CHILD | WS::VISIBLE | type;
        box.rect = {0, 0, 200, 17};
        box.client_rect = box.rect;
        bridge.add_child_view(40, 41, box, 0x0080, L"Button", L"Don't create a folder");
        EXPECT_TRUE(bridge.set_button_state(41, 2));
        EXPECT_EQ(bridge.get_button_check(41), 2u);
        EXPECT_TRUE(bridge.set_button_state(41, 1));
        EXPECT_EQ(bridge.get_button_check(41), 1u);
        EXPECT_TRUE(bridge.set_button_state(41, 0));
        EXPECT_EQ(bridge.get_button_check(41), 0u);
        bridge.destroy_window(41);
    }
    // A two-state checkbox shows BST_INDETERMINATE as checked.
    WindowData plain;
    plain.handle = 42;
    plain.parent = 40;
    plain.style = WS::CHILD | WS::VISIBLE | 0x03u;
    plain.rect = {0, 20, 200, 37};
    plain.client_rect = plain.rect;
    bridge.add_child_view(40, 42, plain, 0x0080, L"Button", L"x");
    EXPECT_TRUE(bridge.set_button_state(42, 2));
    EXPECT_EQ(bridge.get_button_check(42), 1u);
}

// An owner-draw LISTBOX is painted entirely by its owner into a guest-pixel
// overlay above the native list view. Once USER32 claims its input
// (set_control_owns_input), a click there is the list's own WM_LBUTTONDOWN --
// not a hit on the native view underneath, which knows nothing of its items.
TEST_F(CocoaBridgeTest, InputOwningControlOverlayTakesMouse) {
    WindowData parent;
    parent.handle = 130;
    parent.rect = {0, 0, 300, 200};
    parent.client_rect = parent.rect;
    ASSERT_TRUE(bridge.create_window(130, parent).is_ok());
    WindowData list;
    list.handle = 131;
    list.parent = 130;
    list.style = WS::CHILD | WS::VISIBLE | 0x0020 | 0x0040;  // LBS_OWNERDRAWVARIABLE | LBS_HASSTRINGS
    list.rect = {10, 10, 210, 110};
    list.client_rect = {0, 0, 200, 100};
    list.visible = true;
    list.wndproc = 0x401000;
    bridge.add_child_view(130, 131, list, 0x0083, L"ListBox", L"");
    std::vector<u8> pixels(200u * 100u * 4u, 0xFF);
    bridge.update_window_pixels(131, pixels.data(), 200, 100);
    const HWND before = bridge.resolve_client_mouse_target(130, 60, 40);
    EXPECT_NE(before, 131u);  // passes through to the native view
    bridge.set_control_owns_input(131);
    EXPECT_EQ(bridge.resolve_client_mouse_target(130, 60, 40), 131u);
    bridge.update_window_pixels(131, pixels.data(), 200, 100);  // a repaint keeps it
    EXPECT_EQ(bridge.resolve_client_mouse_target(130, 60, 40), 131u);
}

TEST_F(CocoaBridgeTest, TreeViewIsAnInputOwningPixelView) {
    // SysTreeView32's class procedure paints the rows in GDI and takes its
    // own mouse input (control_treeview.cpp).
    WindowData parent;
    parent.handle = 40;
    parent.rect = {0, 0, 400, 360};
    parent.client_rect = {0, 0, 400, 360};
    ASSERT_TRUE(bridge.create_window(40, parent).is_ok());
    WindowData tree;
    tree.handle = 41;
    tree.parent = 40;
    tree.style = WS::CHILD | WS::VISIBLE | 0x7;  // TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT
    tree.rect = {10, 10, 210, 210};
    tree.client_rect = {0, 0, 200, 200};
    tree.visible = true;
    bridge.add_child_view(40, 41, tree, 0, L"SysTreeView32", L"");
    EXPECT_TRUE(bridge.has_control_view(41));
    EXPECT_EQ(bridge.resolve_client_mouse_target(40, 50, 50), 41u);
}

TEST_F(CocoaBridgeTest, LowerStaticWithoutClipSiblingsShowsOverAnUpperOne) {
    // treeview_probe "static paint order": overlapping statics paint top of
    // the z-order first, so a later static without WS_CLIPSIBLINGS paints
    // over an earlier one (an NSIS MUI header's title over its background
    // static); with WS_CLIPSIBLINGS the upper static clips it away. A static
    // with SS_NOTIFY takes clicks, so it keeps the z-order.
    WindowData parent;
    parent.handle = 50;
    parent.rect = {0, 0, 400, 300};
    parent.client_rect = parent.rect;
    ASSERT_TRUE(bridge.create_window(50, parent).is_ok());
    WindowData background;
    background.handle = 51;
    background.parent = 50;
    background.style = WS::CHILD | WS::VISIBLE;
    background.rect = {0, 0, 400, 60};
    background.client_rect = {0, 0, 400, 60};
    background.visible = true;
    bridge.add_child_view(50, 51, background, 0x0082, L"", L"");
    WindowData title = background;
    title.handle = 52;
    title.rect = {100, 10, 300, 30};
    title.client_rect = {0, 0, 200, 20};
    bridge.add_child_view(50, 52, title, 0x0082, L"", L"Title");
    EXPECT_TRUE(bridge.control_view_is_above(52, 51));
    WindowData clipped = title;
    clipped.handle = 53;
    clipped.style = WS::CHILD | WS::VISIBLE | 0x04000000;  // WS_CLIPSIBLINGS
    bridge.add_child_view(50, 53, clipped, 0x0082, L"", L"Clipped");
    EXPECT_FALSE(bridge.control_view_is_above(53, 51));
    WindowData notify = title;
    notify.handle = 54;
    notify.style = WS::CHILD | WS::VISIBLE | 0x0100;  // SS_NOTIFY
    bridge.add_child_view(50, 54, notify, 0x0082, L"", L"Notify");
    EXPECT_FALSE(bridge.control_view_is_above(54, 51));
}
