/// @file test_comdlg32.cpp
/// @brief Unit tests for COMDLG32.dll common dialog stubs

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/ui/comdlg32/comdlg32.hpp>
#include "../wine_staples_test_support.hpp"

#include <algorithm>

using namespace vitreo::winapi;

// =============================================================================
// Thunk Table Tests
// =============================================================================

TEST(Comdlg32Test, ThunksContainExpectedEntries) {
    DllExports exports = create_comdlg32_thunks();
    // + ChooseFontW/A, FindTextW/A, ReplaceTextW/A, PrintDlgW and the three
    // internal dialog / enumeration procedures, + PageSetupDlgW.
    EXPECT_EQ(exports.entries.size(), 20u);
}

TEST(Comdlg32Test, ThunkHasGetFileTitleA) {
    DllExports exports = create_comdlg32_thunks();
    auto it = std::find_if(exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& e) { return e.name == "GetFileTitleA"; });
    ASSERT_NE(it, exports.entries.end());
    EXPECT_EQ(it->stdcall_bytes, 12u);
}

TEST(Comdlg32Test, ThunkHasGetSaveFileNameA) {
    DllExports exports = create_comdlg32_thunks();
    auto it = std::find_if(exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& e) { return e.name == "GetSaveFileNameA"; });
    ASSERT_NE(it, exports.entries.end());
    EXPECT_EQ(it->stdcall_bytes, 4u);
}

TEST(Comdlg32Test, ThunkHasGetOpenFileNameW) {
    DllExports exports = create_comdlg32_thunks();
    auto it = std::find_if(exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& e) { return e.name == "GetOpenFileNameW"; });
    ASSERT_NE(it, exports.entries.end());
    EXPECT_EQ(it->stdcall_bytes, 4u);
}

TEST(Comdlg32Test, ThunkHasGetSaveFileNameW) {
    DllExports exports = create_comdlg32_thunks();
    auto it = std::find_if(exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& e) { return e.name == "GetSaveFileNameW"; });
    ASSERT_NE(it, exports.entries.end());
    EXPECT_EQ(it->stdcall_bytes, 4u);
}

TEST(Comdlg32Test, ThunkHasCommDlgExtendedError) {
    DllExports exports = create_comdlg32_thunks();
    auto it = std::find_if(exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& e) { return e.name == "CommDlgExtendedError"; });
    ASSERT_NE(it, exports.entries.end());
    EXPECT_EQ(it->stdcall_bytes, 0u);
}

TEST(Comdlg32Test, AllHandlersAreCallable) {
    DllExports exports = create_comdlg32_thunks();
    for (const auto& entry : exports.entries) {
        EXPECT_TRUE(entry.handler != nullptr) << "Handler for " << entry.name << " is null";
    }
}

#include <winapi/core/marshaler.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <capsule/vfs/vfs.hpp>
#include <capsule/vfs/host_filesystem.hpp>
#include <filesystem>

TEST(Comdlg32Test, NativeSelectionUsesGuestPathFilterPatternAndBitnessOffsets) {
    using namespace vitreo;
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64);
        GuestMemory memory;
        ASSERT_TRUE(memory.map_region(0x1000, 0x5000, MemoryProtection::ReadWrite).is_ok());
        cpu::CpuState cpu;
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(0x1000);
        cpu.gpr.rcx = 0x2000;
        ASSERT_TRUE(memory.write_u32(0x1004, 0x2000).is_ok());
        Marshaler m(memory);
        m.attach_cpu(cpu);
        capsule::Vfs vfs;
        const auto root = std::filesystem::temp_directory_path().string();
        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root)).is_ok());
        const auto ptr = [&](u32 off32, u32 off64, u64 value) {
            return x64 ? memory.write_u64(0x2000 + off64, value)
                       : memory.write_u32(0x2000 + off32, static_cast<u32>(value));
        };
        ASSERT_TRUE(ptr(28, 48, 0x3000).is_ok());
        ASSERT_TRUE(ptr(12, 24, 0x4000).is_ok());
        ASSERT_TRUE(memory.write_u32(0x2000 + (x64 ? 56 : 32), 256).is_ok());
        ASSERT_TRUE(memory.write_u32(0x2000 + (x64 ? 44 : 24), 1).is_ok());
        ASSERT_TRUE(memory.write_u32(0x2000 + (x64 ? 96 : 52), 0x80000).is_ok());
        ASSERT_TRUE(m.write_wide_string(0x4000, "All files (*.*)").is_ok());
        ASSERT_TRUE(m.write_wide_string(0x4000 + 32, "*.*").is_ok());
        bool shown = false;
        auto exports = create_comdlg32_thunks(nullptr, &vfs,
            [&](const FileDialogRequest& request) -> std::optional<std::string> {
                shown = true;
                EXPECT_TRUE(request.save);
                EXPECT_EQ(request.filter, "*.*");
                return root + "/dialog-validation.txt";
            });
        auto save = std::find_if(exports.entries.begin(), exports.entries.end(),
            [](const auto& e) { return e.name == "GetSaveFileNameW"; });
        ASSERT_NE(save, exports.entries.end());
        save->handler(m);
        ASSERT_TRUE(shown);
        ASSERT_EQ(cpu.gpr.rax, 1u);
        EXPECT_EQ(m.read_wide_string(0x3000).value(), "C:\\dialog-validation.txt");
        EXPECT_EQ(memory.read_u16(0x2000 + (x64 ? 100 : 56)).value(), 3u);
        EXPECT_EQ(memory.read_u16(0x2000 + (x64 ? 102 : 58)).value(), 21u);
        EXPECT_EQ(memory.read_u32(0x2000 + (x64 ? 96 : 52)).value(), 0x80000u);
        // A small caller buffer must fail without overwriting its boundary.
        ASSERT_TRUE(memory.write_u32(0x2000 + (x64 ? 56 : 32), 2).is_ok());
        ASSERT_TRUE(memory.write_u32(0x3004, 0xDEADBEEF).is_ok());
        save->handler(m);
        EXPECT_EQ(cpu.gpr.rax, 0u);
        EXPECT_EQ(memory.read_u32(0x3004).value(), 0xDEADBEEFu);
        auto error = std::find_if(exports.entries.begin(), exports.entries.end(),
            [](const auto& e) { return e.name == "CommDlgExtendedError"; });
        error->handler(m);
        EXPECT_EQ(cpu.gpr.rax, 0x3003u);
    }
}

namespace {

/// One OPENFILENAME / CHOOSECOLOR call at 0x2000 with the argument on the
/// x86 stack or in RCX.
struct DialogGuest {
    explicit DialogGuest(bool x64_abi) : x64(x64_abi) {
        EXPECT_TRUE(memory.map_region(0x1000, 0x5000, vitreo::MemoryProtection::ReadWrite).is_ok());
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(0x1000);
        cpu.gpr.rcx = 0x2000;
        EXPECT_TRUE(memory.write_u32(0x1004, 0x2000).is_ok());
        m.attach_cpu(cpu);
    }
    vitreo::u64 call(DllExports& exports, const char* name) {
        auto e = std::find_if(exports.entries.begin(), exports.entries.end(),
                              [name](const auto& x) { return x.name == name; });
        EXPECT_NE(e, exports.entries.end()) << name;
        cpu.gpr.rax = 0xdead;
        e->handler(m);
        return cpu.gpr.rax;
    }
    vitreo::u64 extended_error(DllExports& exports) { return call(exports, "CommDlgExtendedError"); }
    bool x64;
    vitreo::GuestMemory memory;
    vitreo::cpu::CpuState cpu;
    Marshaler m{memory};
};

}  // namespace

TEST(Comdlg32Test, GetOpenFileNameAWritesAnsiPathOffsetsAndFileTitle) {
    using namespace vitreo;
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64);
        DialogGuest g(x64);
        capsule::Vfs vfs;
        const auto root = std::filesystem::temp_directory_path().string();
        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root)).is_ok());
        const auto ptr = [&](u32 off32, u32 off64, u64 value) {
            return x64 ? g.memory.write_u64(0x2000 + off64, value)
                       : g.memory.write_u32(0x2000 + off32, static_cast<u32>(value));
        };
        // commdlg.h OPENFILENAMEA: lStructSize 88/152, lpstrFilter 12/24,
        // nFilterIndex 24/44, lpstrFile 28/48, nMaxFile 32/56,
        // lpstrFileTitle 36/64, nMaxFileTitle 40/72.
        ASSERT_TRUE(g.memory.write_u32(0x2000, x64 ? 152 : 88).is_ok());
        ASSERT_TRUE(ptr(28, 48, 0x3000).is_ok());
        ASSERT_TRUE(g.memory.write_u32(0x2000 + (x64 ? 56 : 32), 260).is_ok());
        ASSERT_TRUE(ptr(12, 24, 0x4000).is_ok());
        ASSERT_TRUE(g.memory.write_u32(0x2000 + (x64 ? 44 : 24), 2).is_ok());
        ASSERT_TRUE(g.m.write_ansi_string(0x4000, "Text").is_ok());
        ASSERT_TRUE(g.m.write_ansi_string(0x4005, "*.txt").is_ok());
        ASSERT_TRUE(g.m.write_ansi_string(0x400b, "Maps").is_ok());
        ASSERT_TRUE(g.m.write_ansi_string(0x4010, "*.bzn").is_ok());
        ASSERT_TRUE(g.memory.write_u8(0x4016, 0).is_ok());
        ASSERT_TRUE(ptr(36, 64, 0x3800).is_ok());
        ASSERT_TRUE(g.memory.write_u32(0x2000 + (x64 ? 72 : 40), 64).is_ok());
        auto exports = create_comdlg32_thunks(nullptr, &vfs,
            [&](const FileDialogRequest& request) -> std::optional<std::string> {
                EXPECT_FALSE(request.save);
                EXPECT_EQ(request.filter, "*.bzn");
                return root + "/level01.bzn";
            });
        ASSERT_EQ(g.call(exports, "GetOpenFileNameA"), 1u);
        EXPECT_EQ(g.m.read_ansi_string(0x3000).value(), "C:\\level01.bzn");
        EXPECT_EQ(g.memory.read_u16(0x2000 + (x64 ? 100 : 56)).value(), 3u);
        EXPECT_EQ(g.memory.read_u16(0x2000 + (x64 ? 102 : 58)).value(), 11u);
        EXPECT_EQ(g.m.read_ansi_string(0x3800).value(), "level01.bzn");
        // Cancel: FALSE and CommDlgExtendedError 0.
        auto cancel = create_comdlg32_thunks(nullptr, &vfs,
            [](const FileDialogRequest&) -> std::optional<std::string> { return std::nullopt; });
        EXPECT_EQ(g.call(cancel, "GetOpenFileNameA"), 0u);
        EXPECT_EQ(g.extended_error(cancel), 0u);
    }
}

TEST(Comdlg32Test, ChooseColorFollowsTheCHOOSECOLORContractBothAbis) {
    using namespace vitreo;
    // commdlg.h CHOOSECOLOR: lStructSize 36/72, hInstance 8/16, rgbResult
    // 12/24, lpCustColors 16/32, Flags 20/40, lpfnHook 28/56,
    // lpTemplateName 32/64.
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64);
        for (const char* api : {"ChooseColorA", "ChooseColorW"}) {
            SCOPED_TRACE(api);
            DialogGuest g(x64);
            const u32 size = x64 ? 72 : 36, rgb = x64 ? 24 : 12, flags = x64 ? 40 : 20;
            const u32 hook = x64 ? 56 : 28;
            std::optional<u32> seen;
            std::optional<u32> answer = 0x00336699u;
            auto exports = create_comdlg32_thunks(nullptr, nullptr, {},
                [&](u32 initial) { seen = initial; return answer; });
            for (u32 i = 0; i < size; i += 4) ASSERT_TRUE(g.memory.write_u32(0x2000 + i, 0).is_ok());
            ASSERT_TRUE(g.memory.write_u32(0x2000, size).is_ok());
            ASSERT_TRUE(g.memory.write_u32(0x2000 + rgb, 0x00112233u).is_ok());
            // Without CC_RGBINIT the panel starts at black.
            ASSERT_EQ(g.call(exports, api), 1u);
            EXPECT_EQ(seen, 0u);
            EXPECT_EQ(g.memory.read_u32(0x2000 + rgb).value(), 0x00336699u);
            // CC_RGBINIT seeds it with rgbResult.
            ASSERT_TRUE(g.memory.write_u32(0x2000 + flags, 0x1).is_ok());
            ASSERT_EQ(g.call(exports, api), 1u);
            EXPECT_EQ(seen, 0x00336699u);
            // Cancel: FALSE, rgbResult kept, extended error 0.
            answer.reset();
            ASSERT_TRUE(g.memory.write_u32(0x2000 + rgb, 0x00445566u).is_ok());
            EXPECT_EQ(g.call(exports, api), 0u);
            EXPECT_EQ(g.memory.read_u32(0x2000 + rgb).value(), 0x00445566u);
            EXPECT_EQ(g.extended_error(exports), 0u);
            // Wrong lStructSize: CDERR_STRUCTSIZE.
            ASSERT_TRUE(g.memory.write_u32(0x2000, size + 4).is_ok());
            EXPECT_EQ(g.call(exports, api), 0u);
            EXPECT_EQ(g.extended_error(exports), 0x0001u);
            ASSERT_TRUE(g.memory.write_u32(0x2000, size).is_ok());
            // CC_ENABLEHOOK without a hook: CDERR_NOHOOK; with one: the
            // guest-drawn dialog is refused, not silently replaced.
            ASSERT_TRUE(g.memory.write_u32(0x2000 + flags, 0x10).is_ok());
            EXPECT_EQ(g.call(exports, api), 0u);
            EXPECT_EQ(g.extended_error(exports), 0x000Bu);
            ASSERT_TRUE((x64 ? g.memory.write_u64(0x2000 + hook, 0x401000)
                             : g.memory.write_u32(0x2000 + hook, 0x401000)).is_ok());
            EXPECT_EQ(g.call(exports, api), 0u);
            EXPECT_EQ(g.extended_error(exports), 0xFFFFu);
            // CC_ENABLETEMPLATE without hInstance/template: CDERR_NOTEMPLATE.
            ASSERT_TRUE(g.memory.write_u32(0x2000 + flags, 0x20).is_ok());
            EXPECT_EQ(g.call(exports, api), 0u);
            EXPECT_EQ(g.extended_error(exports), 0x0003u);
        }
    }
}

// =============================================================================
// ChooseFontW / FindTextW / ReplaceTextW / PrintDlgW. Expected values:
// Windows 11, tests/oracle_data/wine_staples_batch2_probe{32,64}.expected
// ("-- comdlg32").
// =============================================================================


namespace {

using vitreo::wine_staples_test::GuestCall;
using vitreo::wine_staples_test::find_export;

struct FontPresenterScope {
    explicit FontPresenterScope(vitreo::winapi::FontDialogPresenter p) : presenter(std::move(p)) {
        vitreo::winapi::set_font_dialog_presenter(&presenter);
    }
    ~FontPresenterScope() { vitreo::winapi::set_font_dialog_presenter(nullptr); }
    vitreo::winapi::FontDialogPresenter presenter;
};

}  // namespace

TEST(Comdlg32FontFindPrint, ChooseFontValidatesLikeWindows) {
    using namespace vitreo;
    for (const bool x64 : {false, true}) {
        GuestCall g;
        g.setup(x64);
        auto exports = create_comdlg32_thunks();
        auto& cf_export = *find_export(exports, "ChooseFontW");
        auto& err = *find_export(exports, "CommDlgExtendedError");
        const u32 size = x64 ? 104 : 60;
        const u32 flags_at = x64 ? 36 : 20, min_at = x64 ? 92 : 52, max_at = x64 ? 96 : 56;
        const auto run = [&](u32 struct_size, u32 flags, i32 smin = 0, i32 smax = 0) {
            const GuestAddr cf = g.alloc(size);
            (void)g.memory.write_u32(cf, struct_size);
            (void)g.memory.write_u32(cf + flags_at, flags);
            (void)g.memory.write_u32(cf + min_at, static_cast<u32>(smin));
            (void)g.memory.write_u32(cf + max_at, static_cast<u32>(smax));
            EXPECT_EQ(g.call(cf_export, {cf}), 0u);
            return static_cast<u32>(g.call(err, {}));
        };
        EXPECT_EQ(run(0, 1), 0x0001u) << x64;              // CDERR_STRUCTSIZE
        EXPECT_EQ(run(size + 4, 1), 0x0001u);
        EXPECT_EQ(run(size, 0x9), 0x000Bu);                // CDERR_NOHOOK
        EXPECT_EQ(run(size, 0x11), 0x0006u);               // CDERR_FINDRESFAILURE
        EXPECT_EQ(run(size, 0x21), 0x0008u);               // CDERR_LOCKRESFAILURE
        EXPECT_EQ(run(size, 0x2001, 20, 10), 0x2002u);     // CFERR_MAXLESSTHANMIN
        EXPECT_EQ(g.call(cf_export, {0}), 0u);
        EXPECT_EQ(g.call(err, {}), 0x0002u);               // CDERR_INITIALIZATION
    }
}

TEST(Comdlg32FontFindPrint, ChooseFontWritesTheNativeChoice) {
    using namespace vitreo;
    FontPresenterScope scope([](const FontDialogChoice& initial, bool effects) {
        EXPECT_EQ(initial.family, "Arial");
        EXPECT_DOUBLE_EQ(initial.points, 12.0);  // lfHeight -16 at 96 DPI
        EXPECT_TRUE(effects);
        FontDialogChoice c;
        c.family = "Helvetica";
        c.style = "Bold Oblique";
        c.points = 18.0;
        c.weight = 700;
        c.italic = true;
        c.underline = true;
        c.colorref = 0x00112233;
        return std::optional<FontDialogChoice>(c);
    });
    for (const bool x64 : {false, true}) {
        GuestCall g;
        g.setup(x64);
        auto exports = create_comdlg32_thunks();
        const u32 size = x64 ? 104 : 60;
        const GuestAddr lf = g.alloc(92);
        (void)g.memory.write_u32(lf, static_cast<u32>(-16));
        const std::u16string arial = u"Arial";
        for (usize i = 0; i < arial.size(); ++i) (void)g.memory.write_u16(lf + 28 + i * 2, arial[i]);
        const GuestAddr style = g.alloc(64);
        const GuestAddr cf = g.alloc(size);
        (void)g.memory.write_u32(cf, size);
        g.put_ptr(cf + (x64 ? 24 : 12), lf);
        (void)g.memory.write_u32(cf + (x64 ? 36 : 20), 0x1 | 0x40 | 0x80 | 0x100);  // SCREEN|INIT|USESTYLE|EFFECTS
        g.put_ptr(cf + (x64 ? 80 : 44), style);
        ASSERT_EQ(g.call(*find_export(exports, "ChooseFontW"), {cf}), 1u) << x64;
        EXPECT_EQ(static_cast<i32>(g.u32_at(lf)), -24);           // 18 pt at 96 DPI
        EXPECT_EQ(g.u32_at(lf + 16), 700u);
        EXPECT_EQ(g.memory.read_u8(lf + 20).value(), 1u);
        EXPECT_EQ(g.memory.read_u8(lf + 21).value(), 1u);
        EXPECT_EQ(g.memory.read_u16(lf + 28).value(), u'H');
        EXPECT_EQ(g.u32_at(cf + (x64 ? 32 : 16)), 180u);          // iPointSize
        EXPECT_EQ(g.memory.read_u16(cf + (x64 ? 88 : 48)).value(), 0x2000u | 0x0100u | 0x0200u);
        EXPECT_EQ(g.u32_at(cf + (x64 ? 40 : 24)), 0x00112233u);
        EXPECT_EQ(g.memory.read_u16(style).value(), u'B');
    }
}

TEST(Comdlg32FontFindPrint, FindTextAndPrintDlgValidateLikeWindows) {
    using namespace vitreo;
    for (const bool x64 : {false, true}) {
        GuestCall g;
        g.setup(x64);
        auto exports = create_comdlg32_thunks();
        auto& err = *find_export(exports, "CommDlgExtendedError");
        auto& find = *find_export(exports, "FindTextW");
        const GuestAddr fr = g.alloc(x64 ? 80 : 40);
        EXPECT_EQ(g.call(find, {fr}), 0u);                     // lStructSize 0
        EXPECT_EQ(get_last_error(), error_codes::ERROR_INVALID_PARAMETER);
        EXPECT_EQ(g.call(err, {}), 0x0001u);
        (void)g.memory.write_u32(fr, x64 ? 80 : 40);
        EXPECT_EQ(g.call(find, {fr}), 0u);                     // no owner
        EXPECT_EQ(g.call(err, {}), 0xFFFFu);
        EXPECT_EQ(g.call(find, {0}), 0u);
        EXPECT_EQ(g.call(err, {}), 0x0002u);

        auto& pd_export = *find_export(exports, "PrintDlgW");
        const u32 size = x64 ? 120 : 66;
        const u32 flags_at = x64 ? 40 : 20;
        const auto run = [&](u32 struct_size, u32 flags, bool devmode = false) {
            const GuestAddr pd = g.alloc(size);
            (void)g.memory.write_u32(pd, struct_size);
            (void)g.memory.write_u32(pd + flags_at, flags);
            if (devmode) g.put_ptr(pd + (x64 ? 16 : 8), 0x1234);
            EXPECT_EQ(g.call(pd_export, {pd}), 0u);
            return static_cast<u32>(g.call(err, {}));
        };
        EXPECT_EQ(run(0, 0x400), 0x0001u);
        EXPECT_EQ(run(size, 0x400, true), 0x1003u);            // PDERR_RETDEFFAILURE
        EXPECT_EQ(run(size, 0x1000), 0x000Bu);                 // CDERR_NOHOOK
        EXPECT_EQ(run(size, 0x2040), 0x000Bu);
        EXPECT_EQ(run(size, 0x4000), 0x0003u);                 // CDERR_NOTEMPLATE
        EXPECT_EQ(run(size, 0x400), 0x1008u);                  // no printer: PDERR_NODEFAULTPRN
        EXPECT_EQ(run(size, 0), 0x1008u);
    }
}
