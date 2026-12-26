// SPDX-License-Identifier: LGPL-2.1-only
// A dialog template that names its own window class (DLGTEMPLATE windowClass,
// the DIALOG CLASS statement; Learn "Custom Dialog Boxes"). Expected values
// are measured on Windows 11, x86 and x64:
// tools/oracle_probe/dialog_private_class_probe{32,64}.expected.
#include <gtest/gtest.h>
#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "windowing/resources/dialog_template.hpp"
#include "core/memory/guest_memory.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include <cstring>
#include <string>
#include <vector>
using namespace vitreo;
using namespace vitreo::winapi;

namespace {
constexpr u32 kWsPopup = 0x80000000u;
constexpr u64 kExe = 0x140000000ull;          // an x64 module base (> 32 bits)
constexpr u64 kDefDlgProcW = 0x7ff800001000ull;
constexpr u64 kChainProc = 0x140001000ull;
constexpr u64 kDlgProc = 0x140002000ull;
constexpr u32 kErrorCannotFindWndClass = 1407, kErrorInvalidParameter = 87;

void put_u16(std::vector<u8>& t, u16 v) {
    t.push_back(static_cast<u8>(v));
    t.push_back(static_cast<u8>(v >> 8));
}

/// DLGTEMPLATE, no items: class is a string, or the ordinal form when
/// class_ordinal != 0.
std::vector<u8> dialog_template(const std::wstring& cls, u16 class_ordinal = 0) {
    std::vector<u8> t(18, 0);
    const u32 style = kWsPopup;
    std::memcpy(t.data(), &style, 4);
    const i16 cx = 120, cy = 60;
    std::memcpy(t.data() + 14, &cx, 2);
    std::memcpy(t.data() + 16, &cy, 2);
    put_u16(t, 0);  // menu
    if (class_ordinal != 0) {
        put_u16(t, 0xFFFF);
        put_u16(t, class_ordinal);
    } else {
        for (wchar_t c : cls) put_u16(t, static_cast<u16>(c));
        put_u16(t, 0);
    }
    put_u16(t, 0);  // title
    return t;
}
}  // namespace

class DialogPrivateClass : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr kTemplates = 0x500000;
    GuestMemory memory;
    windowing::HwndManager windows;
    WindowClassManager classes;
    windowing::CocoaBridge bridge;
    windowing::MessageQueue queue;
    DialogManager dialogs{windows, classes, bridge, queue, memory};
    GuestAddr next = kTemplates;

    [[nodiscard]] int ptr() const { return GetParam() ? 8 : 4; }

    void SetUp() override {
        ThreadManager::set_current_thread_id(1);
        ASSERT_TRUE(memory.map_region(kTemplates, 0x10000, MemoryProtection::ReadWrite).is_ok());
        set_predefined_dialog_wndproc_address(false, kDefDlgProcW);
        dialogs.set_guest_64bit(GetParam());
    }
    void TearDown() override { set_predefined_dialog_wndproc_address(false, 0); }

    ATOM reg(const wchar_t* name, u64 proc, int extra, bool unicode = true) {
        WindowClassData c;
        c.class_name = name;
        c.wndproc = proc;
        c.wnd_extra = extra;
        c.hinstance = kExe;
        c.unicode = unicode;
        return classes.register_class(c);
    }

    windowing::HWND create(const std::vector<u8>& tmpl, u64 hinstance = kExe) {
        EXPECT_TRUE(memory.write_bytes(next, tmpl.data(), tmpl.size()).is_ok());
        const GuestAddr at = next;
        next += 0x200;
        set_last_error(0xDEAD);
        return dialogs.create_dialog(hinstance, at, windowing::NULL_HWND, kDlgProc, 0, false, true, false);
    }
};

TEST_P(DialogPrivateClass, TemplateClassIsTheDialogsClassWithItsExtraBytes) {
    // "private class=ProbeDlgClass cbwndextra=46" (x64) / 38 (x86): the
    // application's bytes follow DLGWINDOWEXTRA, zeroed, and the dialog
    // procedure is still DWLP_DLGPROC behind the class's DefDlgProc.
    const int extra = 30 + 2 * ptr();
    const ATOM atom = reg(L"ProbeDlgClass", kDefDlgProcW, extra);
    ASSERT_NE(atom, 0);
    const auto d = create(dialog_template(L"ProbeDlgClass"));
    ASSERT_NE(d, windowing::NULL_HWND);
    const auto* w = windows.find(d);
    ASSERT_NE(w, nullptr);
    EXPECT_EQ(w->class_name, L"ProbeDlgClass");
    EXPECT_EQ(w->class_atom, atom);
    EXPECT_EQ(w->wnd_extra_size, static_cast<u32>(extra));
    ASSERT_EQ(w->extra_bytes.size(), static_cast<usize>(extra));
    for (u8 b : w->extra_bytes) EXPECT_EQ(b, 0);
    EXPECT_EQ(w->dlgproc, kDlgProc);
    EXPECT_EQ(w->wndproc, kDlgProc);  // the predefined dialog procedure
}

TEST_P(DialogPrivateClass, ClassNameIsCaseInsensitiveAndNullInstanceFindsTheExesClass) {
    // "null_inst created=1 ... class=ProbeDlgClass".
    reg(L"ProbeDlgClass", kDefDlgProcW, 30 + 2 * ptr());
    const auto d = create(dialog_template(L"probedlgclass"), 0);
    ASSERT_NE(d, windowing::NULL_HWND);
    EXPECT_EQ(windows.find(d)->class_name, L"ProbeDlgClass");
}

TEST_P(DialogPrivateClass, ExactlyDlgWindowExtraIsAccepted) {
    // "exact created=1 ... cbwndextra=30".
    reg(L"ProbeDlgExact", kDefDlgProcW, 30);
    const auto d = create(dialog_template(L"ProbeDlgExact"));
    ASSERT_NE(d, windowing::NULL_HWND);
    EXPECT_EQ(windows.find(d)->wnd_extra_size, 30u);
}

TEST_P(DialogPrivateClass, ClassProcedureThatCallsDefDlgProcIsTheWindowProcedure) {
    // "chain classproc saw WM_INITDIALOG ... wndproc_is_classproc=1
    //  dwlp_dlgproc_is_dlgproc=1".
    reg(L"ProbeDlgChain", kChainProc, 30 + 2 * ptr());
    const auto d = create(dialog_template(L"ProbeDlgChain"));
    ASSERT_NE(d, windowing::NULL_HWND);
    EXPECT_EQ(windows.find(d)->wndproc, kChainProc);
    EXPECT_EQ(windows.find(d)->dlgproc, kDlgProc);
}

TEST_P(DialogPrivateClass, TooFewExtraBytesFailTheCreation) {
    // "noextra created=0", "short created=0": err=87 on x64, err=0 on x86.
    reg(L"ProbeDlgNoExtra", kDefDlgProcW, 0);
    reg(L"ProbeDlgShort", kDefDlgProcW, 29);
    const u32 expected = GetParam() ? kErrorInvalidParameter : 0u;
    EXPECT_EQ(create(dialog_template(L"ProbeDlgNoExtra")), windowing::NULL_HWND);
    EXPECT_EQ(get_last_error(), expected);
    EXPECT_EQ(create(dialog_template(L"ProbeDlgShort")), windowing::NULL_HWND);
    EXPECT_EQ(get_last_error(), expected);
}

TEST_P(DialogPrivateClass, ApplicationClassDecidesUnicodeThePredefinedClassTheApi) {
    // unicode_wclass_{w,a} is_unicode=1, unicode_aclass_{w,a} is_unicode=0,
    // unicode_predef_w 1, unicode_predef_a 0.
    reg(L"ProbeDlgClass", kDefDlgProcW, 30 + 2 * ptr(), true);
    reg(L"ProbeDlgAnsi", kDefDlgProcW, 30 + 2 * ptr(), false);
    for (bool ansi_api : {false, true}) {
        t_dialog_api_ansi = ansi_api;
        const auto wclass = create(dialog_template(L"ProbeDlgClass"));
        const auto aclass = create(dialog_template(L"ProbeDlgAnsi"));
        const auto predef = create(dialog_template(L""));
        t_dialog_api_ansi = false;
        ASSERT_NE(wclass, windowing::NULL_HWND);
        ASSERT_NE(aclass, windowing::NULL_HWND);
        ASSERT_NE(predef, windowing::NULL_HWND);
        EXPECT_TRUE(windows.find(wclass)->unicode) << ansi_api;
        EXPECT_FALSE(windows.find(aclass)->unicode) << ansi_api;
        EXPECT_EQ(windows.find(predef)->unicode, !ansi_api);
    }
}

TEST_P(DialogPrivateClass, UnregisteredAndOrdinalClassesFailWithCannotFindClass) {
    // "unregistered created=0 err=1407", "by_atom", "ordinal_static" (0x0082)
    // and "ordinal_dialog" (0x8002) alike.
    const ATOM atom = reg(L"ProbeDlgClass", kDefDlgProcW, 30 + 2 * ptr());
    EXPECT_EQ(create(dialog_template(L"ProbeDlgMissing")), windowing::NULL_HWND);
    EXPECT_EQ(get_last_error(), kErrorCannotFindWndClass);
    for (u16 ordinal : {static_cast<u16>(atom), u16{0x0082}, u16{0x8002}}) {
        EXPECT_EQ(create(dialog_template(L"", ordinal)), windowing::NULL_HWND) << ordinal;
        EXPECT_EQ(get_last_error(), kErrorCannotFindWndClass) << ordinal;
    }
}

TEST_P(DialogPrivateClass, NoClassIsThePredefinedDialogClass) {
    // "predef class=#32770 cbwndextra=30".
    const auto d = create(dialog_template(L""));
    ASSERT_NE(d, windowing::NULL_HWND);
    EXPECT_EQ(windows.find(d)->class_name, L"#32770");
    EXPECT_EQ(windows.find(d)->wnd_extra_size, 30u);
}

TEST(DialogTemplateClass, OrdinalFormIsKept) {
    const auto t = dialog_template(L"", 0x0082);
    auto parsed = windowing::parse_dialog_template(t.data(), t.size());
    ASSERT_TRUE(parsed.is_ok());
    EXPECT_TRUE(parsed.value().window_class.empty());
    EXPECT_EQ(parsed.value().window_class_ordinal, 0x0082);
}

INSTANTIATE_TEST_SUITE_P(Bitness, DialogPrivateClass, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });
