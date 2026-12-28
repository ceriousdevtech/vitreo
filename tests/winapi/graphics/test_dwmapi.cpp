#include <gtest/gtest.h>

#include <vitreo/common.hpp>
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/common/vertical_blank.hpp"
#include "winapi/graphics/dwmapi/dwmapi.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <chrono>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

class DwmApiTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(memory_.map_region(0x10000, 0x1000,
                                       MemoryProtection::ReadWrite).is_ok());
        cpu_.mode = cpu::CpuMode::Long;
        marshaler_.attach_cpu(cpu_);
    }

    GuestMemory memory_{};
    cpu::CpuState cpu_{};
    Marshaler marshaler_{memory_};
};

} // namespace

const ExportEntry* find_export(const DllExports& exports, const char* name) {
    for (const auto& entry : exports.entries) {
        if (entry.name == name) return &entry;
    }
    return nullptr;
}

TEST_F(DwmApiTest, ExtendFrameSheetOfGlassMarksClientDrawn) {
    bool client_drawn = false;
    u32 seen_hwnd = 0;
    auto exports = create_dwmapi_thunks([&](u32 hwnd, bool drawn) {
        seen_hwnd = hwnd;
        client_drawn = drawn;
    });
    const auto* entry = find_export(exports, "DwmExtendFrameIntoClientArea");
    ASSERT_NE(entry, nullptr);
    ASSERT_TRUE(static_cast<bool>(entry->handler));

    // MARGINS{-1,-1,-1,-1}: Learn "sheet of glass" -- no window border.
    const GuestAddr margins = 0x10000;
    for (u32 i = 0; i < 4; ++i) {
        ASSERT_TRUE(memory_.write_u32(margins + i * 4, static_cast<u32>(-1))
                        .is_ok());
    }
    cpu_.gpr.rcx = 0x10450;
    cpu_.gpr.rdx = margins;
    entry->handler(marshaler_);
    EXPECT_EQ(static_cast<u32>(cpu_.gpr.rax), 0u);
    EXPECT_EQ(seen_hwnd, 0x10450u);
    EXPECT_TRUE(client_drawn);
}

TEST_F(DwmApiTest, ExtendFrameZeroMarginsClearsClientDrawn) {
    bool client_drawn = true;
    auto exports = create_dwmapi_thunks([&](u32, bool drawn) {
        client_drawn = drawn;
    });
    const auto* entry = find_export(exports, "DwmExtendFrameIntoClientArea");
    ASSERT_NE(entry, nullptr);

    const GuestAddr margins = 0x10000;
    for (u32 i = 0; i < 4; ++i) {
        ASSERT_TRUE(memory_.write_u32(margins + i * 4, 0).is_ok());
    }
    cpu_.gpr.rcx = 0x10451;
    cpu_.gpr.rdx = margins;
    entry->handler(marshaler_);
    EXPECT_FALSE(client_drawn);
}

TEST_F(DwmApiTest, CompositionTimingUsesDisplayRefreshRate) {
    for (const double hz : {60.0, 120.0, 240.0, 59.94}) {
        auto exports = create_dwmapi_thunks({}, hz);
        const auto* entry = find_export(exports, "DwmGetCompositionTimingInfo");
        ASSERT_NE(entry, nullptr);
        ASSERT_TRUE(memory_.write_u32(0x10000, 292));
        cpu_.gpr.rcx = 0;
        cpu_.gpr.rdx = 0x10000;
        entry->handler(marshaler_);
        EXPECT_EQ(cpu_.gpr.rax, 0u);
        const u32 numerator = memory_.read_u32(0x10004).value_or(0);
        const u32 denominator = memory_.read_u32(0x10008).value_or(0);
        ASSERT_NE(denominator, 0u);
        EXPECT_NEAR(static_cast<double>(numerator) / denominator, hz, 0.001);
        EXPECT_EQ(memory_.read_u64(0x1000C).value_or(0),
                  10000000ull * denominator / numerator);
        EXPECT_EQ(memory_.read_u32(0x10014).value_or(0), numerator);
        EXPECT_EQ(memory_.read_u32(0x10018).value_or(0), denominator);
    }
}

// DwmEnableBlurBehindWindow, measured on Windows 11 (interactive session,
// tools/oracle_probe/gfx_media_exports_probe.expected).
TEST_F(DwmApiTest, FlushBlocksUntilTheNextPresent) {
    const DllExports exports = create_dwmapi_thunks({}, 20.0);
    const ExportEntry* flush = find_export(exports, "DwmFlush");
    ASSERT_NE(flush, nullptr);
    flush->handler(marshaler_); // up to the display's next blank
    EXPECT_EQ(cpu_.gpr.rax, 0u);
    const auto begin = std::chrono::steady_clock::now();
    flush->handler(marshaler_);
    flush->handler(marshaler_);
    // Two whole refreshes of 50 ms, less what the first return was late.
    EXPECT_GE(std::chrono::steady_clock::now() - begin,
              std::chrono::milliseconds(60));
}

TEST(VerticalBlankTest, AProcessBehindAGameIsWokenForFewerBlanks) {
    using namespace std::chrono_literals;
    using display_clock::until_vertical_blank;
    using ipc::WindowActivity;
    // 4 ms into a 100 Hz refresh.
    const std::chrono::nanoseconds now = 1s + 4ms;
    for (const auto activity :
         {WindowActivity::Unclassified, WindowActivity::High,
          WindowActivity::Medium, WindowActivity::Low}) {
        EXPECT_EQ(until_vertical_blank(now, 100.0, activity), 6ms);
    }
    // Still a blank, the first one 100 ms or more away.
    EXPECT_EQ(until_vertical_blank(now, 100.0, WindowActivity::Background), 106ms);
    EXPECT_EQ(until_vertical_blank(1s, 100.0, WindowActivity::Background), 100ms);
    EXPECT_EQ(until_vertical_blank(1s + 1ms, 4.0, WindowActivity::Background), 249ms);
    // The first one half a second away while nobody can wait for the frame.
    EXPECT_EQ(until_vertical_blank(now, 100.0, WindowActivity::Background, true), 506ms);
    EXPECT_EQ(until_vertical_blank(now, 100.0, WindowActivity::Low, true), 6ms);
    // No rate is 60 Hz.
    EXPECT_EQ(until_vertical_blank(0ns, 0.0, WindowActivity::High), 16666666ns);
}

TEST_F(DwmApiTest, EnableBlurBehindWindowValidatesLikeWindows) {
    DwmWindowServices services{
        [](u32 hwnd) {
            return hwnd == 0x100 ? DwmWindowKind::TopLevel
                 : hwnd == 0x200 ? DwmWindowKind::Child
                                 : DwmWindowKind::Invalid;
        },
        [](u64 hrgn) { return hrgn == 0x3000; }};
    auto exports = create_dwmapi_thunks({}, 60.0, services);
    const auto* entry = find_export(exports, "DwmEnableBlurBehindWindow");
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->stdcall_bytes, 8u);

    const GuestAddr bb = 0x10000;
    auto call = [&](u64 hwnd, GuestAddr p, u32 flags, u32 enable, u64 rgn) {
        (void)memory_.write_u32(bb, flags);
        (void)memory_.write_u32(bb + 4, enable);
        (void)memory_.write_u64(bb + 8, rgn);      // x64: HRGN at +8
        (void)memory_.write_u32(bb + 16, 0);
        cpu_.gpr.rcx = hwnd;
        cpu_.gpr.rdx = p;
        entry->handler(marshaler_);
        return static_cast<u32>(cpu_.gpr.rax);
    };
    constexpr u32 kInvalid = 0x80070057u;
    EXPECT_EQ(call(0, 0, 1, 1, 0), kInvalid);            // Blur(NULL,NULL)
    EXPECT_EQ(call(0x100, 0, 1, 1, 0), kInvalid);        // Blur(wnd,NULL)
    EXPECT_EQ(call(0, bb, 1, 1, 0), kInvalid);           // Blur(NULL,&bb)
    EXPECT_EQ(call(0x12345678, bb, 1, 1, 0), kInvalid);  // bogus HWND
    EXPECT_EQ(call(0x200, bb, 1, 1, 0), kInvalid);       // child window
    EXPECT_EQ(call(0x100, bb, 1, 1, 0), 0u);             // enable
    EXPECT_EQ(call(0x100, bb, 1, 0, 0), 0u);             // disable
    EXPECT_EQ(call(0x100, bb, 0, 1, 0), kInvalid);       // dwFlags 0
    EXPECT_EQ(call(0x100, bb, 0xFFFFFFF0u, 1, 0), kInvalid);
    EXPECT_EQ(call(0x100, bb, 2, 1, 0x3000), 0u);        // real region
    EXPECT_EQ(call(0x100, bb, 2, 1, 0x4321), 0x8007000Bu);  // ERROR_BAD_FORMAT
    EXPECT_EQ(call(0x100, bb, 4, 1, 0), 0u);             // transition flag
}

// Measured on Windows 11 (tools/oracle_probe/s1win_dwm_probe.expected
// "-- dwm", x64 = x86).
TEST_F(DwmApiTest, WindowAttributesFollowMeasuredRules) {
    constexpr u32 kEHandle = 0x80070006u, kEInvalidArg = 0x80070057u;
    DwmWindowServices services;
    services.classify_window = [](u32 hwnd) {
        return hwnd == 0x100 ? DwmWindowKind::TopLevel
             : hwnd == 0x200 ? DwmWindowKind::Child : DwmWindowKind::Invalid;
    };
    services.frame_bounds = [](u32, i32* r) {
        r[0] = 57; r[1] = 60; r[2] = 343; r[3] = 253;
        return true;
    };
    services.has_frame = [](u32) { return true; };
    auto exports = create_dwmapi_thunks({}, 60.0, services);
    const auto* set = find_export(exports, "DwmSetWindowAttribute");
    const auto* get = find_export(exports, "DwmGetWindowAttribute");
    ASSERT_NE(set, nullptr);
    ASSERT_NE(get, nullptr);
    auto invoke = [&](const ExportEntry* e, u64 hwnd, u64 attr, u64 ptr, u64 size) {
        set_last_error(0xDEAD);
        cpu_.gpr.rcx = hwnd;
        cpu_.gpr.rdx = attr;
        cpu_.gpr.r8 = ptr;
        cpu_.gpr.r9 = size;
        e->handler(marshaler_);
        return static_cast<u32>(cpu_.gpr.rax);
    };
    const GuestAddr out = 0x10100;
    // DWMWA_EXTENDED_FRAME_BOUNDS is the visible frame.
    EXPECT_EQ(invoke(get, 0x100, 9, out, 16), 0u);
    EXPECT_EQ(memory_.read_u32(out).value(), 57u);
    EXPECT_EQ(memory_.read_u32(out + 12).value(), 253u);
    EXPECT_EQ(invoke(get, 0x100, 9, out, 32), 0u);           // larger buffer ok
    EXPECT_EQ(invoke(get, 0x100, 9, out, 8), 0x8007007Au);    // short RECT
    EXPECT_EQ(invoke(get, 0x100, 14, out, 2), kEInvalidArg);  // short DWORD
    for (u64 hwnd : {0x0ull, 0x200ull, 0x7FFF0ull}) {
        EXPECT_EQ(invoke(get, hwnd, 14, out, 4), kEHandle) << hwnd;
        EXPECT_EQ(get_last_error(), 6u);
        EXPECT_EQ(invoke(set, hwnd, 3, out, 4), kEHandle) << hwnd;
        EXPECT_EQ(get_last_error(), 6u);
    }
    EXPECT_EQ(invoke(get, 0x100, 0x7777, out, 4), kEInvalidArg);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    EXPECT_EQ(invoke(get, 0x100, 2, out, 4), kEInvalidArg);   // set-only
    EXPECT_EQ(get_last_error(), 87u);
    EXPECT_EQ(invoke(get, 0x100, 14, 0, 4), kEInvalidArg);
    EXPECT_EQ(invoke(set, 0x100, 9, out, 16), kEInvalidArg);  // get-only
    EXPECT_EQ(get_last_error(), 87u);
    EXPECT_EQ(invoke(set, 0x100, 0, out, 4), kEInvalidArg);
    EXPECT_EQ(invoke(set, 0x100, 0x7777, out, 4), kEInvalidArg);
    EXPECT_EQ(invoke(set, 0x100, 3, 0, 4), kEInvalidArg);
    ASSERT_TRUE(memory_.write_u32(out, 1).is_ok());
    EXPECT_EQ(invoke(set, 0x100, 3, out, 4), 0u);             // TRANSITIONS_FORCEDISABLED
    EXPECT_EQ(invoke(set, 0x100, 3, out, 2), kEInvalidArg);
    EXPECT_EQ(invoke(set, 0x100, 3, out, 8), 0u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    // NCRENDERING_ENABLED follows DWMWA_NCRENDERING_POLICY.
    EXPECT_EQ(invoke(get, 0x100, 1, out, 4), 0u);
    EXPECT_EQ(memory_.read_u32(out).value(), 1u);
    ASSERT_TRUE(memory_.write_u32(out, 1).is_ok());           // DWMNCRP_DISABLED
    EXPECT_EQ(invoke(set, 0x100, 2, out, 4), 0u);
    EXPECT_EQ(invoke(get, 0x100, 1, out, 4), 0u);
    EXPECT_EQ(memory_.read_u32(out).value(), 0u);
    EXPECT_EQ(invoke(get, 0x100, 14, out, 4), 0u);            // CLOAKED
    EXPECT_EQ(memory_.read_u32(out).value(), 0u);
    EXPECT_EQ(invoke(get, 0x100, 37, out, 4), 0u);            // visible border
    EXPECT_EQ(memory_.read_u32(out).value(), 1u);
    // Frame appearance of the host-drawn frame and DWMWA_CLOAK cannot be
    // honoured: answered like a build without the attribute.
    ASSERT_TRUE(memory_.write_u32(out, 1).is_ok());
    EXPECT_EQ(invoke(set, 0x100, 20, out, 4), kEInvalidArg);
    EXPECT_EQ(invoke(set, 0x100, 13, out, 4), kEInvalidArg);
    ASSERT_TRUE(memory_.write_u32(out, 0).is_ok());
    EXPECT_EQ(invoke(set, 0x100, 13, out, 4), 0u);            // uncloak
}

TEST_F(DwmApiTest, ExtendFrameTimingAndDefWindowProcMeasured) {
    DwmWindowServices services;
    services.classify_window = [](u32 hwnd) {
        return hwnd == 0x100 ? DwmWindowKind::TopLevel
             : hwnd == 0x200 ? DwmWindowKind::Child : DwmWindowKind::Invalid;
    };
    auto exports = create_dwmapi_thunks({}, 60.0, services);
    const auto* extend = find_export(exports, "DwmExtendFrameIntoClientArea");
    const auto* timing = find_export(exports, "DwmGetCompositionTimingInfo");
    const auto* dwp = find_export(exports, "DwmDefWindowProc");
    ASSERT_NE(extend, nullptr);
    ASSERT_NE(timing, nullptr);
    ASSERT_NE(dwp, nullptr);
    const GuestAddr margins = 0x10000;
    for (u32 i = 0; i < 4; ++i) ASSERT_TRUE(memory_.write_u32(margins + i * 4, 1).is_ok());
    auto call2 = [&](const ExportEntry* e, u64 a, u64 b) {
        set_last_error(0xDEAD);
        cpu_.gpr.rcx = a;
        cpu_.gpr.rdx = b;
        e->handler(marshaler_);
        return static_cast<u32>(cpu_.gpr.rax);
    };
    EXPECT_EQ(call2(extend, 0x100, margins), 0u);
    EXPECT_EQ(get_last_error(), 0u);
    EXPECT_EQ(call2(extend, 0x7FFF0, margins), 0x80070057u);
    EXPECT_EQ(get_last_error(), 1400u);
    EXPECT_EQ(call2(extend, 0, margins), 0x80070057u);
    EXPECT_EQ(get_last_error(), 1400u);
    EXPECT_EQ(call2(extend, 0x200, margins), 0x80070057u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    const GuestAddr info = 0x10100;
    ASSERT_TRUE(memory_.write_u32(info, 292).is_ok());
    EXPECT_EQ(call2(timing, 0x100, info), 0x80070057u);   // hwnd must be NULL
    EXPECT_EQ(call2(timing, 0, info), 0u);
    ASSERT_TRUE(memory_.write_u32(info, 8).is_ok());
    EXPECT_EQ(call2(timing, 0, info), 0x88980090u);
    // DwmDefWindowProc: not handled, *plResult untouched.
    const GuestAddr lr = 0x10400;
    ASSERT_TRUE(memory_.write_u64(lr, 5).is_ok());
    cpu_.gpr.rcx = 0x100;
    cpu_.gpr.rdx = 0x84;   // WM_NCHITTEST
    cpu_.gpr.r8 = 0;
    cpu_.gpr.r9 = 0;
    cpu_.gpr.rsp = 0x10800;
    ASSERT_TRUE(memory_.write_u64(0x10800 + 0x28, lr).is_ok());
    dwp->handler(marshaler_);
    EXPECT_EQ(static_cast<u32>(cpu_.gpr.rax), 0u);
    EXPECT_EQ(memory_.read_u64(lr).value(), 5u);
}


TEST_F(DwmApiTest, ColorizationUnsupportedPreservesOutputsAndX86Abi) {
    const auto exports = create_dwmapi_thunks();
    const auto* entry = find_export(exports, "DwmGetColorizationColor");
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->stdcall_bytes, 8u); // dwmapi.h: two pointers, WINAPI
    for (const bool mode64 : {false, true}) {
        if (mode64) cpu_.init_long_mode(); else cpu_.init_protected_mode();
        cpu_.gpr.rsp = 0x10800;
        cpu_.gpr.rcx = 0x10000;
        cpu_.gpr.rdx = 0x10004;
        ASSERT_TRUE(memory_.write_u32(0x10804, 0x10000));
        ASSERT_TRUE(memory_.write_u32(0x10808, 0x10004));
        ASSERT_TRUE(memory_.write_u32(0x10000, 0x11223344));
        ASSERT_TRUE(memory_.write_u32(0x10004, 0x55667788));
        set_last_error(123);
        entry->handler(marshaler_);
        EXPECT_EQ(static_cast<u32>(cpu_.gpr.rax), 0x80004001u);
        EXPECT_EQ(memory_.read_u32(0x10000).value(), 0x11223344u);
        EXPECT_EQ(memory_.read_u32(0x10004).value(), 0x55667788u);
        EXPECT_EQ(get_last_error(), 123u);
    }
}

// DwmSetIconicThumbnail / DwmSetIconicLivePreviewBitmap /
// DwmInvalidateIconicBitmaps: tests/oracle_data/ui_staples_probe64.expected
// ("dwm" lines; the x86 recording is identical).
TEST_F(DwmApiTest, IconicBitmapsFollowMeasuredRules) {
    constexpr u32 kTop = 0x10010, kChild = 0x10020, kNoAttr = 0x10030;
    constexpr u64 kDib32 = 0x5000, kDib24 = 0x5001, kDdb = 0x5002, kBig = 0x5003, kWide = 0x5004,
                  kThumbMax = 0x5005, kThumbTall = 0x5006, kLiveMax = 0x5007, kLiveOver = 0x5008;
    DwmWindowServices services;
    services.classify_window = [](u32 hwnd) {
        if (hwnd == kTop || hwnd == kNoAttr) return DwmWindowKind::TopLevel;
        if (hwnd == kChild) return DwmWindowKind::Child;
        return DwmWindowKind::Invalid;
    };
    services.bitmap_info = [](u64 h, DwmBitmapInfo& info) {
        switch (h) {
        case kDib32: info = {true, 32, 64, 64}; return true;
        case kDib24: info = {true, 24, 64, 64}; return true;
        case kDdb: info = {false, 32, 64, 64}; return true;
        case kBig: info = {true, 32, 2000, 2000}; return true;
        case kWide: info = {true, 32, 201, 10}; return true;
        case kThumbMax: info = {true, 32, 200, 108}; return true;
        case kThumbTall: info = {true, 32, 10, 109}; return true;
        case kLiveMax: info = {true, 32, 300, 200}; return true;
        case kLiveOver: info = {true, 32, 301, 200}; return true;
        default: return false;
        }
    };
    services.window_size = [](u32, i32& w, i32& h) { w = 300; h = 200; return true; };
    auto exports = create_dwmapi_thunks({}, 60.0, services);
    const auto* thumb = find_export(exports, "DwmSetIconicThumbnail");
    const auto* live = find_export(exports, "DwmSetIconicLivePreviewBitmap");
    const auto* inval = find_export(exports, "DwmInvalidateIconicBitmaps");
    const auto* attr = find_export(exports, "DwmSetWindowAttribute");
    ASSERT_NE(thumb, nullptr);
    ASSERT_NE(live, nullptr);
    ASSERT_NE(inval, nullptr);
    ASSERT_NE(attr, nullptr);
    EXPECT_EQ(thumb->stdcall_bytes, 12);
    EXPECT_EQ(live->stdcall_bytes, 16);
    EXPECT_EQ(inval->stdcall_bytes, 4);
    struct Result { u32 hr, err; };
    const auto run = [&](const ExportEntry* e, u64 a0, u64 a1, u64 a2, u64 a3) {
        cpu_.gpr.rcx = a0; cpu_.gpr.rdx = a1; cpu_.gpr.r8 = a2; cpu_.gpr.r9 = a3;
        set_last_error(0xDEAD);
        e->handler(marshaler_);
        return Result{static_cast<u32>(cpu_.gpr.rax), get_last_error()};
    };
    const auto both = [&](u32 hwnd, u64 bmp, u32 flags, u32 hr, u32 err) {
        const Result t = run(thumb, hwnd, bmp, flags, 0);
        EXPECT_EQ(t.hr, hr) << std::hex << hwnd << " " << bmp;
        EXPECT_EQ(t.err, err) << std::hex << hwnd << " " << bmp;
        const Result l = run(live, hwnd, bmp, 0, flags);
        EXPECT_EQ(l.hr, hr) << std::hex << hwnd << " " << bmp;
        EXPECT_EQ(l.err, err) << std::hex << hwnd << " " << bmp;
    };
    constexpr u32 kE = 0x80070057u;
    // dwm inval noattr: S_OK without any attribute, error untouched.
    EXPECT_EQ(run(inval, kTop, 0, 0, 0).hr, 0u);
    EXPECT_EQ(run(inval, kTop, 0, 0, 0).err, 0xDEADu);
    // noattr_b32: the error is 0 past the bitmap checks.
    both(kTop, kDib32, 0, kE, 0);
    const GuestAddr value = 0x10000;
    ASSERT_TRUE(memory_.write_u32(value, 1).is_ok());
    EXPECT_EQ(run(attr, kTop, 10, value, 4).hr, 0u);   // attr10 (HAS_ICONIC_BITMAP) alone suffices
    both(kTop, kDib32, 0, 0, 0);                        // attr_b32 / attr10_only
    both(kTop, kDib32, 1, 0, 0);                        // attr_b32_frame
    both(kTop, kDib32, 0xFFFFFFFFu, 0, 0);              // flags unchecked
    both(kTop, kDib24, 0, kE, 0xDEAD);                  // attr_b24
    both(kTop, kDdb, 0, kE, 0xDEAD);                    // attr_ddb
    both(kTop, 0, 0, kE, 0xDEAD);                       // attr_null_bmp
    both(kTop, 0x9999, 0, kE, 6);                       // attr_bad_bmp
    both(0, kDib32, 0, kE, 0xDEAD);                     // null_hwnd
    both(0x123456, kDib32, 0, kE, 1400);                // bad_hwnd
    both(kChild, kDib32, 0, kE, 0);                     // child
    both(kNoAttr, kDib32, 0, kE, 0);                    // hidden_noattr
    // attr_big: thumbnail rejected before the error reset, live after.
    EXPECT_EQ(run(thumb, kTop, kBig, 0, 0).err, 0xDEADu);
    EXPECT_EQ(run(live, kTop, kBig, 0, 0).err, 0u);
    EXPECT_EQ(run(live, kTop, kBig, 0, 0).hr, kE);
    // dwm thumb_max 200 x 108.
    EXPECT_EQ(run(thumb, kTop, kThumbMax, 0, 0).hr, 0u);
    EXPECT_EQ(run(thumb, kTop, kWide, 0, 0).hr, kE);
    EXPECT_EQ(run(thumb, kTop, kThumbTall, 0, 0).hr, kE);
    // dwm livesize: bounded by the window rectangle.
    EXPECT_EQ(run(live, kTop, kLiveMax, 0x10000, 0).hr, 0u);
    EXPECT_EQ(run(live, kTop, kLiveOver, 0, 0).hr, kE);
    EXPECT_EQ(run(live, kTop, kLiveOver, 0, 0).err, 0u);
    // dwm inval null / bad / child.
    EXPECT_EQ(run(inval, 0, 0, 0, 0).hr, kE);
    EXPECT_EQ(run(inval, 0, 0, 0, 0).err, 0xDEADu);
    EXPECT_EQ(run(inval, 0x123456, 0, 0, 0).err, 1400u);
    EXPECT_EQ(run(inval, kChild, 0, 0, 0).hr, 0u);
    // attr10_cleared.
    ASSERT_TRUE(memory_.write_u32(value, 0).is_ok());
    EXPECT_EQ(run(attr, kTop, 10, value, 4).hr, 0u);
    both(kTop, kDib32, 0, kE, 0);
}
