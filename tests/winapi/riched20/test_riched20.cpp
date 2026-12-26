// Riched20.dll / Riched32.dll exports: the Windows 11 export tables of
// System32 and SysWOW64 (llvm-objdump -p): riched20 ordinals 2-10 and no
// DllGetVersion; riched32 exports nothing. x86 bytes from the exports'
// return instructions.
#include "winapi/ui/riched20/riched20.hpp"

#include <gtest/gtest.h>
#include <algorithm>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

TEST(Riched20Test, ExportsMatchTheWindowsExportTable) {
    for (bool x64 : {false, true}) {
        auto exports = create_riched20_thunks(x64, {});
        struct Want { const char* name; unsigned ordinal; unsigned bytes; };
        const Want want[] = {{"CreateTextServices", 4, 12}, {"REExtendedRegisterClass", 8, 0},
                             {"RichEdit10ANSIWndProc", 9, 16}, {"RichEditANSIWndProc", 10, 16}};
        for (const auto& w : want) {
            const auto it = std::find_if(exports.entries.begin(), exports.entries.end(),
                                         [&](const ExportEntry& e) { return e.name == w.name; });
            ASSERT_NE(it, exports.entries.end()) << w.name;
            EXPECT_EQ(it->ordinal, w.ordinal) << w.name;
            EXPECT_EQ(it->stdcall_bytes, w.bytes) << w.name;
            EXPECT_FALSE(it->internal) << w.name;
        }
        for (const auto& e : exports.entries) EXPECT_NE(e.name, "DllGetVersion");
        EXPECT_TRUE(exports.lifecycle.unloads_on_last_free);
        EXPECT_TRUE(static_cast<bool>(exports.lifecycle.process_attach));
    }
    auto r32 = create_riched32_thunks({});
    for (const auto& e : r32.entries) EXPECT_TRUE(e.internal) << e.name;
    EXPECT_TRUE(static_cast<bool>(r32.lifecycle.process_attach));
}

TEST(Riched20Test, LoadingRegistersTheMeasuredClasses) {
    std::vector<std::pair<std::wstring, bool>> registered;
    std::vector<std::wstring> unregistered;
    RichEditModuleServices s;
    s.register_class = [&](std::wstring_view n, bool unicode, GuestAddr, GuestAddr proc) {
        registered.emplace_back(std::wstring(n), unicode);
        EXPECT_NE(proc, 0u);
    };
    s.unregister_class = [&](std::wstring_view n, GuestAddr) { unregistered.emplace_back(n); return true; };
    s.export_address = [](const char*, const char* name) -> GuestAddr { return std::string(name).size(); };
    auto r20 = create_riched20_thunks(false, s);
    r20.lifecycle.process_attach(0x10000000);
    auto r32 = create_riched32_thunks(s);
    r32.lifecycle.process_attach(0x20000000);
    // richedit_classes_probe: riched20 -> RichEdit20W (Unicode), RichEdit20A
    // (ANSI); riched32 -> RICHEDIT (ANSI).
    ASSERT_EQ(registered.size(), 3u);
    EXPECT_EQ(registered[0], std::make_pair(std::wstring(L"RichEdit20W"), true));
    EXPECT_EQ(registered[1], std::make_pair(std::wstring(L"RichEdit20A"), false));
    EXPECT_EQ(registered[2], std::make_pair(std::wstring(L"RICHEDIT"), false));
    r32.lifecycle.process_detach(0x20000000);
    ASSERT_EQ(unregistered.size(), 1u);
    EXPECT_EQ(unregistered[0], L"RICHEDIT");
}
