// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_treeview_control.cpp
/// @brief SysTreeView32 class procedure through SendMessageW, both bitnesses.
///
/// Expected values come from tools/oracle_probe/treeview_probe.c
/// (tests/oracle_data/treeview_probe{32,64}.expected, Windows 11): insert
/// placement (TVI_FIRST / LAST / SORT, an unknown hInsertAfter), every
/// TVGN_*, TVM_EXPAND's notifications only while TVIS_EXPANDEDONCE is clear,
/// the selection notification order, TVM_SETITEM's TVN_ITEMCHANGING veto,
/// TVM_DELETEITEM's children-first TVN_DELETEITEM and caret move, the item
/// height and indent rules, the measured columns and hit-test zones, check
/// box toggling and the custom-draw stages.

#include <gtest/gtest.h>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <vitreo/common.hpp>
#include <windowing/cocoa/cocoa_bridge.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/graphics/gdi32/gdi32.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/user32/messages/message_send.hpp>

#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::windowing;
using namespace vitreo::winapi::tv;

namespace {

constexpr u32 WM_NOTIFY = 0x4E, WM_PRINTCLIENT = 0x318, WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202,
              WM_KEYDOWN = 0x100, WM_GETDLGCODE = 0x87;
constexpr u64 kParentProc = 0x401000;

struct Seen {
    i32 code = 0;
    u32 action = 0;
    u64 old_item = 0, new_item = 0;
    u32 old_state = 0, new_state = 0;
    u32 new_mask = 0;
    u32 stage = 0;
    u64 spec = 0;
    Rect rc;
    u32 change_new = 0, change_old = 0;
    i32 img_old = 0, img_new = 0;
};

class TreeViewControlTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr DATA = 0x10000, STACK = 0x80000;
    static constexpr GuestAddr INS = DATA, TEXT = DATA + 0x200, ITEM = DATA + 0x400, BUF = DATA + 0x500,
                               RECTP = DATA + 0x600, HIT = DATA + 0x700;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(DATA, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(STACK, 0x4000, MemoryProtection::ReadWrite).is_ok());
        if (x64()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = STACK + 0x2000;
        marshaler.attach_cpu(cpu);
        gdi.set_guest_memory(&memory);
        msm.set_gdi_manager(&gdi);
        msm.set_wndproc_callback([this](HWND h, u32 msg, u64, u64 lp, u64) -> u64 {
            if (h != parent || msg != WM_NOTIFY) return 0;
            Seen s;
            s.code = static_cast<i32>(memory.read_u32(lp + (x64() ? 16 : 8)).value());
            const u32 b = x64() ? 24 : 12;
            const u32 item = x64() ? 56 : 40;  // sizeof(TVITEM)
            if (s.code == NM_CUSTOMDRAW) {
                s.stage = memory.read_u32(lp + b).value();
                const u32 r = b + (x64() ? 16 : 8);
                s.rc = {static_cast<i32>(memory.read_u32(lp + r).value()), static_cast<i32>(memory.read_u32(lp + r + 4).value()),
                        static_cast<i32>(memory.read_u32(lp + r + 8).value()), static_cast<i32>(memory.read_u32(lp + r + 12).value())};
                s.spec = ptr(lp + r + 16);
                seen.push_back(s);
                return s.stage == 1 ? prepaint_ret : item_ret;
            }
            if (s.code == TVN_SELCHANGINGW || s.code == TVN_SELCHANGEDW || s.code == TVN_ITEMEXPANDINGW ||
                s.code == TVN_ITEMEXPANDEDW || s.code == TVN_DELETEITEMW) {
                s.action = memory.read_u32(lp + b).value();
                const GuestAddr old_at = lp + (x64() ? 32 : 16), new_at = old_at + item;
                s.old_item = ptr(old_at + (x64() ? 8 : 4));
                s.old_state = memory.read_u32(old_at + (x64() ? 16 : 8)).value();
                s.new_item = ptr(new_at + (x64() ? 8 : 4));
                s.new_state = memory.read_u32(new_at + (x64() ? 16 : 8)).value();
                s.new_mask = memory.read_u32(new_at).value();
            } else if (s.code == TVN_ITEMCHANGINGW || s.code == TVN_ITEMCHANGEDW) {
                s.new_item = ptr(lp + (x64() ? 32 : 16));
                s.change_new = memory.read_u32(lp + (x64() ? 40 : 20)).value();
                s.change_old = memory.read_u32(lp + (x64() ? 44 : 24)).value();
            } else if (s.code == NM_TVSTATEIMAGECHANGING) {
                s.new_item = ptr(lp + b);
                s.img_old = static_cast<i32>(memory.read_u32(lp + (x64() ? 32 : 16)).value());
                s.img_new = static_cast<i32>(memory.read_u32(lp + (x64() ? 36 : 20)).value());
            }
            seen.push_back(s);
            return s.code == veto_code ? 1 : 0;
        });
        WindowData p;
        p.class_name = L"parent";
        p.style = 0x00CF0000;
        p.wndproc = kParentProc;
        p.rect = {0, 0, 640, 480};
        p.client_rect = p.rect;
        parent = hwnd_mgr.create(p);
    }

    bool x64() const { return GetParam(); }
    u64 ptr(GuestAddr at) { return x64() ? memory.read_u64(at).value() : memory.read_u32(at).value(); }
    void write_ptr(GuestAddr at, u64 v) {
        if (x64()) (void)memory.write_u64(at, v); else (void)memory.write_u32(at, static_cast<u32>(v));
    }
    u64 special(u32 low) { return x64() ? 0xFFFFFFFFFFFF0000ull | low : 0xFFFF0000ull | low; }
    u64 tvi_root() { return special(0); }
    u64 tvi_first() { return special(1); }
    u64 tvi_last() { return special(2); }
    u64 tvi_sort() { return special(3); }

    HWND make_tree(u32 style = 0x50000000u | TVS_HASLINES | TVS_HASBUTTONS | TVS_LINESATROOT) {
        WindowData d;
        d.class_name = L"SysTreeView32";
        d.style = style;
        d.parent = parent;
        d.ctrl_id = 7;
        d.visible = true;
        d.rect = {0, 0, 200, 200};
        d.client_rect = {0, 0, 200, 200};
        const HWND h = hwnd_mgr.create(d);
        (void)send(h, TVM_SETITEMHEIGHT, 16, 0);  // fonts differ from Windows: fix the row height
        seen.clear();
        return h;
    }

    u64 send(HWND hwnd, u32 msg, u64 wp, u64 lp) {
        const u64 args[4] = {hwnd, msg, wp, lp};
        for (usize i = 0; i < 4; ++i) {
            if (x64()) {
                u64* gp[4] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
                *gp[i] = args[i];
            } else {
                EXPECT_TRUE(memory.write_u32(cpu.gpr.rsp + 4 + i * 4, static_cast<u32>(args[i])).is_ok());
            }
        }
        impl_SendMessageW(marshaler, msm);
        return x64() ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFF);
    }

    // TVITEMW offsets (CommCtrl.h; treeview_probe build).
    u32 o_item() const { return x64() ? 8 : 4; }
    u32 o_state() const { return x64() ? 16 : 8; }
    u32 o_smask() const { return x64() ? 20 : 12; }
    u32 o_text() const { return x64() ? 24 : 16; }
    u32 o_cch() const { return x64() ? 32 : 20; }
    u32 o_children() const { return x64() ? 44 : 32; }
    u32 o_lparam() const { return x64() ? 48 : 36; }

    u64 insert(HWND h, u64 parent_item, u64 after, const char16_t* text, u32 extra_mask = 0, u32 state = 0,
               u32 smask = 0, i32 children = 0) {
        for (u32 i = 0; i < 0x80; i += 4) (void)memory.write_u32(INS + i, 0);
        const u32 P = x64() ? 8 : 4;
        write_ptr(INS, parent_item);
        write_ptr(INS + P, after);
        const GuestAddr it = INS + 2 * P;
        (void)memory.write_u32(it, TVIF_TEXT | TVIF_PARAM | extra_mask);
        for (usize i = 0; text[i]; ++i) (void)memory.write_u16(TEXT + i * 2, text[i]);
        (void)memory.write_u16(TEXT + std::char_traits<char16_t>::length(text) * 2, 0);
        write_ptr(it + o_text(), TEXT);
        write_ptr(it + o_lparam(), 0x100 + next_lparam++);
        (void)memory.write_u32(it + o_state(), state);
        (void)memory.write_u32(it + o_smask(), smask);
        (void)memory.write_u32(it + o_children(), static_cast<u32>(children));
        return send(h, TVM_INSERTITEMW, 0, INS);
    }
    u64 next(HWND h, u32 code, u64 item = 0) { return send(h, TVM_GETNEXTITEM, code, item); }
    u32 state(HWND h, u64 item) { return static_cast<u32>(send(h, TVM_GETITEMSTATE, item, 0xFFFF)); }
    std::vector<i32> codes() {
        std::vector<i32> out;
        for (const auto& s : seen) if (s.code != NM_CUSTOMDRAW) out.push_back(s.code);
        return out;
    }
    static u64 pt(i32 x, i32 y) { return (static_cast<u64>(static_cast<u16>(y)) << 16) | static_cast<u16>(x); }

    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
    HandleTable handles;
    GdiManager gdi{handles};
    HwndManager hwnd_mgr;
    MessageQueue queue;
    CocoaBridge bridge;
    MessageSendManager msm{hwnd_mgr, queue, bridge};
    HWND parent = 0;
    std::vector<Seen> seen;
    i32 veto_code = 0;
    u64 prepaint_ret = 0, item_ret = 0;
    u32 next_lparam = 0;
};

INSTANTIATE_TEST_SUITE_P(Bitness, TreeViewControlTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace

TEST_P(TreeViewControlTest, InsertPlacesItemsAndNavigates) {
    const HWND h = make_tree();
    // treeview_probe "insert": Apple, Banana (LAST), Cherry (FIRST),
    // Bilberry (SORT: before a first Cherry), A1/A2 under Apple, Elder after
    // Apple, Bad with an unknown hInsertAfter: last.
    const u64 a = insert(h, tvi_root(), tvi_last(), u"Apple");
    const u64 b = insert(h, tvi_root(), tvi_last(), u"Banana");
    const u64 c = insert(h, tvi_root(), tvi_first(), u"Cherry");
    const u64 d = insert(h, tvi_root(), tvi_sort(), u"Bilberry");
    const u64 a1 = insert(h, a, tvi_last(), u"A1");
    const u64 a2 = insert(h, a, tvi_last(), u"A2");
    const u64 e = insert(h, tvi_root(), a, u"Elder");
    const u64 z = insert(h, 0, tvi_last(), u"Zed");
    const u64 bad = insert(h, tvi_root(), 0x1234, u"Bad");
    for (u64 v : {a, b, c, d, a1, a2, e, z, bad}) EXPECT_NE(v, 0u);
    EXPECT_EQ(send(h, TVM_INSERTITEMW, 0, 0), 0u);  // NULL lParam
    EXPECT_EQ(send(h, TVM_GETCOUNT, 0, 0), 9u);
    EXPECT_EQ(next(h, TVGN_ROOT), d);
    EXPECT_EQ(next(h, TVGN_NEXT, d), c);
    EXPECT_EQ(next(h, TVGN_NEXT, c), a);
    EXPECT_EQ(next(h, TVGN_NEXT, a), e);
    EXPECT_EQ(next(h, TVGN_NEXT, e), b);
    EXPECT_EQ(next(h, TVGN_NEXT, b), z);
    EXPECT_EQ(next(h, TVGN_NEXT, z), bad);
    EXPECT_EQ(next(h, TVGN_NEXT, bad), 0u);
    EXPECT_EQ(next(h, TVGN_PREVIOUS, d), 0u);
    EXPECT_EQ(next(h, TVGN_CHILD, a), a1);
    EXPECT_EQ(next(h, TVGN_CHILD, 0), d);           // "child_of_null"
    EXPECT_EQ(next(h, TVGN_CHILD, tvi_root()), d);  // "child_of_root"
    EXPECT_EQ(next(h, TVGN_PARENT, a1), a);
    EXPECT_EQ(next(h, TVGN_PARENT, a), 0u);
    // NEXT/PREVIOUSVISIBLE walk the expanded traversal from any item
    // ("nav i4 nextvis=i5", "nav i4 prevvis=i0", "nav i7 prevvis=i0").
    EXPECT_EQ(next(h, TVGN_NEXTVISIBLE, a), e);     // a is collapsed
    EXPECT_EQ(next(h, TVGN_NEXTVISIBLE, a1), a2);
    EXPECT_EQ(next(h, TVGN_PREVIOUSVISIBLE, a1), a);
    EXPECT_EQ(next(h, TVGN_PREVIOUSVISIBLE, e), a);
    EXPECT_EQ(next(h, TVGN_NEXTVISIBLE, a2), e);
    EXPECT_EQ(next(h, TVGN_LASTVISIBLE), bad);
    EXPECT_EQ(next(h, TVGN_FIRSTVISIBLE), d);
    EXPECT_EQ(next(h, TVGN_CARET), 0u);
    EXPECT_EQ(next(h, TVGN_DROPHILITE), 0u);
    EXPECT_EQ(next(h, TVGN_NEXTSELECTED, a), 0u);
    EXPECT_EQ(send(h, TVM_MAPHTREEITEMTOACCID, a, 0), 1u);  // "accid item0=1"
    EXPECT_EQ(send(h, TVM_MAPACCIDTOHTREEITEM, 1, 0), a);
    // An item with children reports cChildren 1 (TVIF_CHILDREN auto).
    for (u32 i = 0; i < 0x40; i += 4) (void)memory.write_u32(ITEM + i, 0);
    (void)memory.write_u32(ITEM, TVIF_CHILDREN | TVIF_STATE | TVIF_TEXT);
    write_ptr(ITEM + o_item(), a);
    write_ptr(ITEM + o_text(), BUF);
    (void)memory.write_u32(ITEM + o_cch(), 4);
    EXPECT_EQ(send(h, TVM_GETITEMW, 0, ITEM), 1u);
    EXPECT_EQ(memory.read_u32(ITEM + o_children()).value(), 1u);
    EXPECT_EQ(memory.read_u16(BUF).value(), u'A');
    EXPECT_EQ(memory.read_u16(BUF + 6).value(), 0u);  // cch 4: "App"
    EXPECT_TRUE(codes().empty());                       // inserting sends nothing
}

TEST_P(TreeViewControlTest, ExpandNotifiesOnlyBeforeExpandedOnce) {
    const HWND h = make_tree();
    const u64 a = insert(h, tvi_root(), tvi_last(), u"Apple");
    const u64 b = insert(h, tvi_root(), tvi_last(), u"Banana");
    (void)insert(h, a, tvi_last(), u"A1");
    EXPECT_EQ(send(h, TVM_EXPAND, TVE_EXPAND, a), 1u);
    EXPECT_EQ(codes(), (std::vector<i32>{TVN_ITEMEXPANDINGW, TVN_ITEMEXPANDEDW}));
    EXPECT_EQ(seen[0].action, TVE_EXPAND);
    EXPECT_EQ(seen[0].new_item, a);
    EXPECT_EQ(seen[0].new_mask, 0x3Eu);       // IMAGE|PARAM|STATE|HANDLE|SELECTEDIMAGE
    EXPECT_EQ(seen[0].new_state, 0u);
    EXPECT_EQ(seen[1].new_state, TVIS_EXPANDED);
    EXPECT_EQ(state(h, a), TVIS_EXPANDED | TVIS_EXPANDEDONCE);  // 0x60
    seen.clear();
    EXPECT_EQ(send(h, TVM_EXPAND, TVE_EXPAND, a), 1u);  // "again ret=1", silent
    EXPECT_EQ(send(h, TVM_EXPAND, TVE_COLLAPSE, a), 1u);
    EXPECT_EQ(send(h, TVM_EXPAND, TVE_TOGGLE, a), 1u);
    EXPECT_TRUE(codes().empty());
    EXPECT_EQ(send(h, TVM_EXPAND, TVE_EXPAND, b), 0u);  // no children
    EXPECT_EQ(send(h, TVM_EXPAND, 0, a), 0u);           // code 0
    EXPECT_EQ(send(h, TVM_EXPAND, TVE_EXPAND, 0), 0u);  // NULL
    // COLLAPSE|COLLAPSERESET deletes the children and keeps cChildren 1.
    seen.clear();
    EXPECT_EQ(send(h, TVM_EXPAND, TVE_COLLAPSE | TVE_COLLAPSERESET, a), 1u);
    EXPECT_EQ(codes(), (std::vector<i32>{TVN_DELETEITEMW}));
    EXPECT_EQ(send(h, TVM_GETCOUNT, 0, 0), 2u);
    EXPECT_EQ(state(h, a), 0u);
}

TEST_P(TreeViewControlTest, SelectionOrderVetoAndHiddenChild) {
    const HWND h = make_tree();
    const u64 a = insert(h, tvi_root(), tvi_last(), u"Apple");
    const u64 b = insert(h, tvi_root(), tvi_last(), u"Banana");
    const u64 c = insert(h, tvi_root(), tvi_last(), u"Cherry");
    const u64 a1 = insert(h, a, tvi_last(), u"A1");
    EXPECT_EQ(send(h, TVM_SELECTITEM, TVGN_CARET, b), 1u);
    EXPECT_EQ(codes(), (std::vector<i32>{TVN_SELCHANGINGW, TVN_ITEMCHANGINGW, TVN_ITEMCHANGEDW, TVN_SELCHANGEDW}));
    EXPECT_EQ(seen[0].action, TVC_UNKNOWN);
    EXPECT_EQ(seen[0].old_item, 0u);
    EXPECT_EQ(seen[0].new_item, b);
    EXPECT_EQ(seen[0].new_mask, 0x1Cu);  // HANDLE|STATE|PARAM
    EXPECT_EQ(seen[1].change_new, TVIS_SELECTED);
    EXPECT_EQ(seen[3].new_state, TVIS_SELECTED);
    EXPECT_EQ(next(h, TVGN_CARET), b);
    seen.clear();
    EXPECT_EQ(send(h, TVM_SELECTITEM, TVGN_CARET, b), 1u);  // "select b again"
    EXPECT_TRUE(codes().empty());
    veto_code = TVN_SELCHANGINGW;
    EXPECT_EQ(send(h, TVM_SELECTITEM, TVGN_CARET, c), 0u);  // "select c vetoed ret=0"
    EXPECT_EQ(next(h, TVGN_CARET), b);
    veto_code = 0;
    // A child of a collapsed item: deselect, select, expand, SELCHANGED.
    seen.clear();
    EXPECT_EQ(send(h, TVM_SELECTITEM, TVGN_CARET, a1), 1u);
    EXPECT_EQ(codes(), (std::vector<i32>{TVN_SELCHANGINGW, TVN_ITEMCHANGINGW, TVN_ITEMCHANGEDW, TVN_ITEMCHANGINGW,
                                         TVN_ITEMCHANGEDW, TVN_ITEMEXPANDINGW, TVN_ITEMEXPANDEDW, TVN_SELCHANGEDW}));
    EXPECT_EQ(seen[1].new_item, b);
    EXPECT_EQ(seen[3].new_item, a1);
    EXPECT_EQ(seen[5].new_item, a);
    EXPECT_EQ(state(h, a) & TVIS_EXPANDED, TVIS_EXPANDED);
    EXPECT_EQ(send(h, TVM_SELECTITEM, TVGN_DROPHILITE, c), 1u);
    EXPECT_EQ(next(h, TVGN_DROPHILITE), c);
    EXPECT_EQ(send(h, TVM_SELECTITEM, 99, b), 0u);  // "select code99 ret=0"
    seen.clear();
    EXPECT_EQ(send(h, TVM_SELECTITEM, TVGN_CARET, 0), 1u);  // "select NULL ret=1"
    EXPECT_EQ(next(h, TVGN_CARET), 0u);
    EXPECT_EQ(codes(), (std::vector<i32>{TVN_SELCHANGINGW, TVN_ITEMCHANGINGW, TVN_ITEMCHANGEDW, TVN_SELCHANGEDW}));
}

TEST_P(TreeViewControlTest, SetItemStateNotifiesAndVetoKeepsOldState) {
    const HWND h = make_tree();
    const u64 b = insert(h, tvi_root(), tvi_last(), u"Banana");
    const auto set = [&](u32 st, u32 mask) {
        for (u32 i = 0; i < 0x40; i += 4) (void)memory.write_u32(ITEM + i, 0);
        (void)memory.write_u32(ITEM, TVIF_STATE);
        write_ptr(ITEM + o_item(), b);
        (void)memory.write_u32(ITEM + o_state(), st);
        (void)memory.write_u32(ITEM + o_smask(), mask);
        return send(h, TVM_SETITEMW, 0, ITEM);
    };
    EXPECT_EQ(set(TVIS_BOLD, TVIS_BOLD), 1u);
    EXPECT_EQ(codes(), (std::vector<i32>{TVN_ITEMCHANGINGW, TVN_ITEMCHANGEDW}));
    EXPECT_EQ(seen[0].change_new, 0x10u);
    EXPECT_EQ(seen[0].change_old, 0u);
    EXPECT_EQ(set(0x2000, TVIS_STATEIMAGEMASK), 1u);   // INDEXTOSTATEIMAGEMASK(2)
    EXPECT_EQ(set(0x100, TVIS_OVERLAYMASK), 1u);       // INDEXTOOVERLAYMASK(1)
    EXPECT_EQ(state(h, b), 0x2110u);                   // "setitem overlay1 ... state=2110"
    EXPECT_EQ(set(TVIS_SELECTED, TVIS_SELECTED), 1u);  // does not move the caret
    EXPECT_EQ(next(h, TVGN_CARET), 0u);
    seen.clear();
    veto_code = TVN_ITEMCHANGINGW;
    EXPECT_EQ(set(0, TVIS_BOLD), 1u);                  // "bold off vetoed ret=1 state=2112"
    EXPECT_EQ(state(h, b), 0x2112u);
    EXPECT_EQ(codes(), (std::vector<i32>{TVN_ITEMCHANGINGW}));
    veto_code = 0;
    // TVIF_STATE in TVM_GETITEM writes the whole state, whatever stateMask.
    for (u32 i = 0; i < 0x40; i += 4) (void)memory.write_u32(ITEM + i, 0);
    (void)memory.write_u32(ITEM, TVIF_STATE);
    write_ptr(ITEM + o_item(), b);
    (void)memory.write_u32(ITEM + o_smask(), TVIS_BOLD);
    EXPECT_EQ(send(h, TVM_GETITEMW, 0, ITEM), 1u);
    EXPECT_EQ(memory.read_u32(ITEM + o_state()).value(), 0x2112u);
    EXPECT_EQ(memory.read_u32(ITEM + o_smask()).value(), static_cast<u32>(TVIS_BOLD));
    write_ptr(ITEM + o_item(), 0);
    EXPECT_EQ(send(h, TVM_GETITEMW, 0, ITEM), 0u);     // "getitem NULL ret=0"
    EXPECT_EQ(send(h, TVM_SETITEMW, 0, ITEM), 0u);
}

TEST_P(TreeViewControlTest, DeleteSendsChildrenFirstAndMovesTheCaret) {
    const HWND h = make_tree();
    const u64 a = insert(h, tvi_root(), tvi_last(), u"Apple");
    const u64 b = insert(h, tvi_root(), tvi_last(), u"Banana");
    const u64 a1 = insert(h, a, tvi_last(), u"A1");
    const u64 a2 = insert(h, a, tvi_last(), u"A2");
    (void)send(h, TVM_EXPAND, TVE_EXPAND, a);
    (void)send(h, TVM_SELECTITEM, TVGN_CARET, a);
    seen.clear();
    EXPECT_EQ(send(h, TVM_DELETEITEM, 0, a), 1u);
    // treeview_probe "delete a": DELETEITEM A1, A2, Apple; the deleted
    // caret's ITEMCHANGING/ED (0x42 -> 0x40); the next sibling selected with
    // itemOld NULL.
    EXPECT_EQ(codes(), (std::vector<i32>{TVN_DELETEITEMW, TVN_DELETEITEMW, TVN_DELETEITEMW, TVN_ITEMCHANGINGW,
                                         TVN_ITEMCHANGEDW, TVN_SELCHANGINGW, TVN_ITEMCHANGINGW, TVN_ITEMCHANGEDW,
                                         TVN_SELCHANGEDW}));
    EXPECT_EQ(seen[0].old_item, a1);
    EXPECT_EQ(seen[1].old_item, a2);
    EXPECT_EQ(seen[2].old_item, a);
    EXPECT_EQ(seen[3].change_old, TVIS_SELECTED | TVIS_EXPANDEDONCE);
    EXPECT_EQ(seen[3].change_new, static_cast<u32>(TVIS_EXPANDEDONCE));
    EXPECT_EQ(seen[5].old_item, 0u);
    EXPECT_EQ(seen[5].new_item, b);
    EXPECT_EQ(next(h, TVGN_CARET), b);
    EXPECT_EQ(send(h, TVM_DELETEITEM, 0, a), 0u);  // "delete a again ret=0"
    EXPECT_EQ(send(h, TVM_DELETEITEM, 0, 0), 1u);  // "delete NULL ret=1 count=0"
    EXPECT_EQ(send(h, TVM_GETCOUNT, 0, 0), 0u);
}

TEST_P(TreeViewControlTest, HeightIndentColorsAndDefaults) {
    const HWND h = make_tree();
    // treeview_probe "setitemheight" / "setindent" / "colors" / "misc".
    EXPECT_EQ(send(h, TVM_SETITEMHEIGHT, 15, 0), 16u);
    EXPECT_EQ(send(h, TVM_GETITEMHEIGHT, 0, 0), 14u);
    EXPECT_EQ(send(h, TVM_SETITEMHEIGHT, 1, 0), 14u);
    EXPECT_EQ(send(h, TVM_GETITEMHEIGHT, 0, 0), 1u);
    (void)send(h, TVM_SETITEMHEIGHT, 0, 0);
    EXPECT_EQ(send(h, TVM_GETITEMHEIGHT, 0, 0), 1u);
    (void)send(h, TVM_SETITEMHEIGHT, 33, 0);
    EXPECT_EQ(send(h, TVM_GETITEMHEIGHT, 0, 0), 32u);
    (void)send(h, TVM_SETITEMHEIGHT, 3, 0);
    EXPECT_EQ(send(h, TVM_GETITEMHEIGHT, 0, 0), 2u);
    EXPECT_EQ(send(h, TVM_GETINDENT, 0, 0), 19u);
    EXPECT_EQ(send(h, TVM_SETINDENT, 5, 0), 0u);
    EXPECT_EQ(send(h, TVM_GETINDENT, 0, 0), 5u);
    (void)send(h, TVM_SETINDENT, 0, 0);
    EXPECT_EQ(send(h, TVM_GETINDENT, 0, 0), 17u);
    EXPECT_EQ(send(h, TVM_GETTEXTCOLOR, 0, 0), 0xFFFFFFFFu);
    EXPECT_EQ(send(h, TVM_GETLINECOLOR, 0, 0), 0xFF000000u);
    EXPECT_EQ(send(h, TVM_GETINSERTMARKCOLOR, 0, 0), 0xFF000000u);
    EXPECT_EQ(send(h, TVM_SETTEXTCOLOR, 0, 0x060504), 0xFFFFFFFFu);
    EXPECT_EQ(send(h, TVM_GETTEXTCOLOR, 0, 0), 0x060504u);
    EXPECT_EQ(static_cast<i32>(send(h, TVM_GETSCROLLTIME, 0, 0)), -1);
    EXPECT_EQ(static_cast<i32>(send(h, TVM_SETSCROLLTIME, 50, 0)), -1);
    EXPECT_EQ(send(h, TVM_GETSCROLLTIME, 0, 0), 50u);
    EXPECT_EQ(send(h, TVM_SETEXTENDEDSTYLE, 0x4, 0x4), 0u);
    EXPECT_EQ(send(h, TVM_SETEXTENDEDSTYLE, 0, 0x10), 4u);  // mask 0: every bit
    EXPECT_EQ(send(h, TVM_GETEXTENDEDSTYLE, 0, 0), 0x10u);
    EXPECT_EQ(send(h, TVM_SETBORDER, TVSBF_XBORDER | TVSBF_YBORDER, pt(3, 4)), 3u);
    EXPECT_EQ(send(h, TVM_SETAUTOSCROLLINFO, 4, 200), 1u);
    EXPECT_EQ(send(h, TVM_GETSELECTEDCOUNT, 0, 0), 0u);
    EXPECT_EQ(send(h, CCM_GETUNICODEFORMAT, 0, 0), 1u);
    EXPECT_EQ(send(h, CCM_GETVERSION, 0, 0), 6u);
    EXPECT_EQ(send(h, WM_GETDLGCODE, 0, 0), 0x81u);         // "dlgcode=81"
    EXPECT_EQ(send(h, TVM_GETIMAGELIST, TVSIL_STATE, 0), 0u);
    EXPECT_EQ(send(h, TVM_SETIMAGELIST, 1, 0x1234), 0u);    // not TVSIL_NORMAL / TVSIL_STATE
    EXPECT_EQ(send(h, TVM_ENDEDITLABELNOW, 0, 0), 1u);      // "endeditlabelnow ret=1"
    const u64 x = insert(h, tvi_root(), tvi_last(), u"X");
    EXPECT_EQ(send(h, TVM_EDITLABELW, 0, x), 0u);           // no TVS_EDITLABELS
    EXPECT_EQ(send(h, TVM_CREATEDRAGIMAGE, 0, x), 0u);      // no normal image list
}

TEST(TreeViewGeometry, ColumnsAndHitZonesMatchWindows) {
    // treeview_probe "geometry" (indent 19, DEFAULT_GUI_FONT; textwidth
    // Alpha=27 -> label 22..53; "hittest row y=8": [0]8 [3]10 [22]4 [54]20).
    LayoutParams p;
    p.style = TVS_HASLINES | TVS_HASBUTTONS | TVS_LINESATROOT;
    Columns c = columns(p, 0, true, 27);
    EXPECT_EQ(c.indent_end, 3);
    EXPECT_EQ(c.button_left, 3);
    EXPECT_EQ(c.button_right, 22);
    EXPECT_EQ(c.text_left, 22);
    EXPECT_EQ(c.text_right, 53);
    c = columns(p, 1, false, 44);  // "Child one" without children: indent to 41
    EXPECT_EQ(c.indent_end, 41);
    EXPECT_EQ(c.text_left, 41);
    EXPECT_EQ(c.text_right, 89);
    // Normal 16 x 16 image list ("variant=1"): button 6..21, icon 22..40.
    p.normal_list = true;
    p.image_cx = 16;
    c = columns(p, 0, true, 27);
    EXPECT_EQ(c.button_left, 6);
    EXPECT_EQ(c.image_left, 22);
    EXPECT_EQ(c.image_right, 41);
    EXPECT_EQ(c.text_left, 41);
    // Check boxes, 13 wide ("cbrow y=8": [22]40 [35]4).
    p.normal_list = false;
    p.image_cx = 0;
    p.state_cx = 13;
    c = columns(p, 0, true, 27);
    EXPECT_EQ(c.state_left, 22);
    EXPECT_EQ(c.state_right, 35);
    EXPECT_EQ(c.text_left, 35);
    // No lines at root ("variant=3", style 0): text at 3 + 19 x level.
    p.style = 0;
    p.state_cx = 0;
    EXPECT_EQ(columns(p, 0, false, 27).text_left, 3);
    EXPECT_EQ(columns(p, 2, false, 27).text_left, 41);

    TreeModel model;
    TreeItem a;
    a.handle = 0x100;
    a.children = {0x200};
    a.state = TVIS_EXPANDED;
    TreeItem a1;
    a1.handle = 0x200;
    a1.parent = 0x100;
    model.items.emplace(0x100, a);
    model.items.emplace(0x200, a1);
    model.roots = {0x100};
    const auto rows = shown_rows(model);
    ASSERT_EQ(rows.size(), 2u);
    LayoutParams q;
    q.style = TVS_HASLINES | TVS_HASBUTTONS | TVS_LINESATROOT;
    const auto width = [](u64) { return 27; };
    const auto at = [&](i32 x, i32 y) { return hit_test(model, rows, q, 16, 200, 200, x, y, width); };
    EXPECT_EQ(at(0, 8).flags, TVHT_ONITEMINDENT);
    EXPECT_EQ(at(3, 8).flags, TVHT_ONITEMBUTTON);
    EXPECT_EQ(at(22, 8).flags, TVHT_ONITEMLABEL);
    EXPECT_EQ(at(53, 8).flags, TVHT_ONITEMLABEL);  // the right edge is on the label
    EXPECT_EQ(at(54, 8).flags, TVHT_ONITEMRIGHT);
    EXPECT_EQ(at(200, 8).flags, TVHT_ONITEMRIGHT);  // "(200,5)=20/i0"
    EXPECT_EQ(at(200, 8).item, 0x100u);
    EXPECT_EQ(at(201, 8).flags, TVHT_TORIGHT);
    EXPECT_EQ(at(-1, 8).flags, TVHT_TOLEFT);
    EXPECT_EQ(at(5, -1).flags, TVHT_ABOVE);
    EXPECT_EQ(at(-1, -1).flags, TVHT_ABOVE | TVHT_TOLEFT);  // 0x900
    EXPECT_EQ(at(5, 200).flags, TVHT_NOWHERE);              // "(5,200)=1"
    EXPECT_EQ(at(5, 201).flags, TVHT_BELOW);
    EXPECT_EQ(at(21, 24).flags, TVHT_ONITEMINDENT);  // child without children
    EXPECT_EQ(at(41, 24).item, 0x200u);
    EXPECT_EQ(at(5, 40).flags, TVHT_NOWHERE);  // "hittest below"

    // Item heights (treeview_probe "fontheight"): tmHeight + 3, even.
    EXPECT_EQ(natural_item_height(13, false, 0), 16);
    EXPECT_EQ(natural_item_height(12, false, 0), 14);
    EXPECT_EQ(natural_item_height(12, true, 0), 15);
    EXPECT_EQ(natural_item_height(20, false, 0), 22);
    EXPECT_EQ(natural_item_height(42, true, 0), 45);
    // Check box toggling: checked -> 1, anything else -> 2.
    EXPECT_EQ(toggled_check(1), 2u);
    EXPECT_EQ(toggled_check(2), 1u);
    EXPECT_EQ(toggled_check(3), 2u);  // "set state image 3 then space: old=3 new=2"
}

TEST_P(TreeViewControlTest, CheckBoxesStartAtImageOneAndSpaceToggles) {
    const HWND h = make_tree(0x50000000u | TVS_HASLINES | TVS_CHECKBOXES);
    const u64 a = insert(h, tvi_root(), tvi_last(), u"Alpha");
    EXPECT_EQ(state(h, a) & TVIS_STATEIMAGEMASK, 0x1000u);  // "cb after insert state=1000"
    (void)send(h, TVM_SELECTITEM, TVGN_CARET, a);
    seen.clear();
    (void)send(h, WM_KEYDOWN, 0x20, 0x00390001);
    EXPECT_EQ(codes(), (std::vector<i32>{TVN_KEYDOWN, NM_TVSTATEIMAGECHANGING, TVN_ITEMCHANGINGW, TVN_ITEMCHANGEDW}));
    EXPECT_EQ(seen[1].img_old, 1);
    EXPECT_EQ(seen[1].img_new, 2);
    EXPECT_EQ(state(h, a) & TVIS_STATEIMAGEMASK, 0x2000u);
    seen.clear();
    veto_code = NM_TVSTATEIMAGECHANGING;
    (void)send(h, WM_KEYDOWN, 0x20, 0x00390001);
    EXPECT_EQ(codes(), (std::vector<i32>{TVN_KEYDOWN, NM_TVSTATEIMAGECHANGING}));
    EXPECT_EQ(state(h, a) & TVIS_STATEIMAGEMASK, 0x2000u);
    veto_code = 0;
}

TEST_P(TreeViewControlTest, ClickSendsNmClickBeforeSelectingByMouse) {
    const HWND h = make_tree();
    (void)insert(h, tvi_root(), tvi_last(), u"Alpha");
    const u64 b = insert(h, tvi_root(), tvi_last(), u"Beta");
    seen.clear();
    // Beta's row is 16..32; its label starts at 22 (LINESATROOT).
    (void)send(h, WM_LBUTTONDOWN, 1, pt(25, 24));
    (void)send(h, WM_LBUTTONUP, 0, pt(25, 24));
    const auto c = codes();
    ASSERT_GE(c.size(), 2u);
    EXPECT_EQ(c[0], NM_CLICK);  // "click beta label": NM_CLICK, then the selection
    EXPECT_EQ(c[1], TVN_SELCHANGINGW);
    EXPECT_EQ(seen[1].action, TVC_BYMOUSE);
    EXPECT_EQ(next(h, TVGN_CARET), b);
    // NM_CLICK returning nonzero stops the default processing.
    (void)send(h, TVM_SELECTITEM, TVGN_CARET, 0);
    veto_code = NM_CLICK;
    seen.clear();
    (void)send(h, WM_LBUTTONDOWN, 1, pt(25, 24));
    (void)send(h, WM_LBUTTONUP, 0, pt(25, 24));
    EXPECT_EQ(codes(), (std::vector<i32>{NM_CLICK}));
    EXPECT_EQ(next(h, TVGN_CARET), 0u);
}

TEST_P(TreeViewControlTest, CustomDrawStagesAndItemRows) {
    const HWND h = make_tree();
    const u64 a = insert(h, tvi_root(), tvi_last(), u"Alpha");
    const u64 a1 = insert(h, a, tvi_last(), u"Child");
    const u64 b = insert(h, tvi_root(), tvi_last(), u"Beta");
    (void)send(h, TVM_EXPAND, TVE_EXPAND, a);
    prepaint_ret = 0x30;  // CDRF_NOTIFYITEMDRAW | CDRF_NOTIFYPOSTPAINT
    item_ret = 0x10;      // CDRF_NOTIFYPOSTPAINT
    seen.clear();
    const u32 dc = gdi.create_compatible_dc(0);
    (void)send(h, WM_PRINTCLIENT, dc, 4);
    // treeview_probe "WM_PRINTCLIENT": PREPAINT (the client rect), then
    // ITEMPREPAINT / ITEMPOSTPAINT per row with the full row rectangle,
    // POSTPAINT.
    std::vector<u32> stages;
    for (const auto& s : seen) if (s.code == NM_CUSTOMDRAW) stages.push_back(s.stage);
    EXPECT_EQ(stages, (std::vector<u32>{0x1, 0x10001, 0x10002, 0x10001, 0x10002, 0x10001, 0x10002, 0x2}));
    ASSERT_EQ(seen.size(), 8u);
    EXPECT_EQ(seen[0].rc.right, 200);
    EXPECT_EQ(seen[0].rc.bottom, 200);
    EXPECT_EQ(seen[1].spec, a);
    EXPECT_EQ(seen[3].spec, a1);
    EXPECT_EQ(seen[5].spec, b);
    EXPECT_EQ(seen[3].rc.left, 0);
    EXPECT_EQ(seen[3].rc.top, 16);
    EXPECT_EQ(seen[3].rc.right, 200);
    EXPECT_EQ(seen[3].rc.bottom, 32);
    (void)gdi.delete_dc(dc);
}
