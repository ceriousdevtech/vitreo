/// @file test_gdi32_arcs_maskblt.cpp
/// @brief Arc / ArcTo / AngleArc / Chord / Pie / MaskBlt / GetBrushOrgEx
///        against Windows 11 (tests/oracle_data/gdi_arc_maskblt_probe{64,32}
///        .expected, recorded by tools/oracle_probe/gdi_arc_maskblt_probe.c).
///
/// The test replays the probe through the gdi32 exports in both guest
/// modes and prints the same lines. Return values, last errors, GetPath
/// output and current positions must match exactly; drawn pixels are
/// compared by count and extent (GDI's own line rasterizer is not
/// reproduced pixel for pixel), MaskBlt pixels exactly.

#include <gtest/gtest.h>
#include <winapi/graphics/gdi32/gdi32.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/cpu/state/cpu_state.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kMem = 0x10000;
constexpr GuestAddr kStack = 0x3F000;
constexpr i32 W = 24, H = 24;

class GdiArcProbe {
public:
    explicit GdiArcProbe(bool wide) : wide_(wide) {
        (void)memory_.map_region(kMem, 0x40000, MemoryProtection::ReadWrite);
        (void)memory_.map_region(GdiManager::GDI_DIB_SCRATCH_BASE, GdiManager::GDI_DIB_SCRATCH_SIZE,
                                 MemoryProtection::ReadWrite);
        mgr_.set_guest_memory(&memory_);
        exports_ = make_gdi32_exports(mgr_);
    }

    u64 call(const std::string& name, const std::vector<u64>& args) {
        cpu_ = cpu::CpuState{};
        if (wide_) cpu_.init_long_mode(); else cpu_.init_protected_mode();
        cpu_.gpr.rsp = kStack;
        if (wide_) {
            u64* regs[] = {&cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
            for (usize i = 0; i < args.size(); ++i) {
                if (i < 4) *regs[i] = args[i];
                else (void)memory_.write_u64(kStack + 0x28 + (i - 4) * 8, args[i]);
            }
        } else {
            for (usize i = 0; i < args.size(); ++i)
                (void)memory_.write_u32(kStack + 4 + i * 4, static_cast<u32>(args[i]));
        }
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        auto it = std::find_if(exports_.entries.begin(), exports_.entries.end(),
                               [&](const auto& e) { return e.name == name; });
        if (it == exports_.entries.end()) {
            ADD_FAILURE() << "no export " << name;
            return 0;
        }
        it->handler(m);
        return wide_ ? cpu_.gpr.rax : static_cast<u32>(cpu_.gpr.rax);
    }

    static u64 f32(float v) {
        u32 bits = 0;
        std::memcpy(&bits, &v, 4);
        return bits;
    }

    void out(const std::string& line) { lines_.push_back(line); }

    void result(const std::string& label, const std::string& name, const std::vector<u64>& args) {
        set_last_error(0xdead);
        const u64 r = call(name, args);
        out(label + " " + std::to_string(static_cast<i32>(r)) + " " + std::to_string(get_last_error()));
    }

    void clear() {
        for (i32 i = 0; i < W * H; ++i) (void)memory_.write_u32(bits_ + i * 4, 0x00FFFFFF);
    }

    void dump(const std::string& label) {
        int black = 0, grayn = 0, other = 0, l = W, t = H, r = -1, b = -1;
        std::string rows;
        for (i32 y = 0; y < H; ++y) {
            int first = -1, last = -1;
            for (i32 x = 0; x < W; ++x) {
                const u32 v = memory_.read_u32(bits_ + (y * W + x) * 4).value() & 0x00FFFFFF;
                if (v == 0x00FFFFFF) continue;
                if (v == 0) ++black; else if (v == 0x00808080) ++grayn; else ++other;
                if (first < 0) first = x;
                last = x;
                l = std::min(l, x);
                t = std::min(t, y);
                r = std::max(r, x);
                b = std::max(b, y);
            }
            if (first >= 0) rows += " " + std::to_string(y) + ":" + std::to_string(first) + "-" + std::to_string(last);
        }
        char text[160];
        std::snprintf(text, sizeof(text), "pixels %s black=%d gray=%d other=%d box=%d,%d,%d,%d rows", label.c_str(),
                      black, grayn, other, l, t, r + 1, b + 1);
        out(text + rows);
    }

    void path(const std::string& label) {
        const i32 n = static_cast<i32>(call("GetPath", {dc_, 0, 0, 0}));
        std::string line = "path " + label + " n=" + std::to_string(n);
        if (n > 0) {
            (void)call("GetPath", {dc_, kMem + 0x2000, kMem + 0x3000, static_cast<u64>(n)});
            for (i32 i = 0; i < n; ++i) {
                const i32 x = static_cast<i32>(memory_.read_u32(kMem + 0x2000 + i * 8).value());
                const i32 y = static_cast<i32>(memory_.read_u32(kMem + 0x2004 + i * 8).value());
                const u32 type = memory_.read_u8(kMem + 0x3000 + i).value();
                line += " " + std::to_string(x) + "," + std::to_string(y) + "/" + std::to_string(type);
            }
        }
        out(line);
    }

    void cp(const std::string& label) {
        (void)call("GetCurrentPositionEx", {dc_, kMem + 0x1000});
        out("cp " + label + " " + std::to_string(static_cast<i32>(memory_.read_u32(kMem + 0x1000).value())) + "," +
            std::to_string(static_cast<i32>(memory_.read_u32(kMem + 0x1004).value())));
    }

    void figure(const std::string& label, const std::string& name, const std::vector<u64>& args) {
        (void)call("MoveToEx", {dc_, 2, 20, 0});
        (void)call("BeginPath", {dc_});
        result(label + "-path", name, args);
        (void)call("EndPath", {dc_});
        path(label);
        cp(label + "-path");
        clear();
        (void)call("MoveToEx", {dc_, 2, 20, 0});
        result(label + "-draw", name, args);
        dump(label);
        cp(label + "-draw");
    }

    std::vector<std::string> run();

    bool wide_;
    HandleTable handles_;
    GdiManager mgr_{handles_};
    GuestMemory memory_;
    cpu::CpuState cpu_;
    DllExports exports_;
    Handle dc_{0};
    GuestAddr bits_{0};
    std::vector<std::string> lines_;
};

std::vector<std::string> GdiArcProbe::run() {
    const GuestAddr bmi = kMem + 0x100;
    (void)memory_.write_u32(bmi + 0, 40);
    (void)memory_.write_u32(bmi + 4, W);
    (void)memory_.write_u32(bmi + 8, static_cast<u32>(-H));
    (void)memory_.write_u16(bmi + 12, 1);
    (void)memory_.write_u16(bmi + 14, 32);
    dc_ = static_cast<Handle>(call("CreateCompatibleDC", {0}));
    const Handle dib = static_cast<Handle>(call("CreateDIBSection", {dc_, bmi, 0, kMem + 0x80, 0, 0}));
    bits_ = wide_ ? memory_.read_u64(kMem + 0x80).value() : memory_.read_u32(kMem + 0x80).value();
    (void)call("SelectObject", {dc_, dib});
    (void)call("SelectObject", {dc_, call("GetStockObject", {7})});  // BLACK_PEN
    const Handle gray = static_cast<Handle>(call("CreateSolidBrush", {0x808080}));
    (void)call("SelectObject", {dc_, gray});

    const std::vector<u64> quarter{2, 2, 20, 20, 20, 11, 11, 2};
    auto with_dc = [&](Handle h, std::vector<u64> rest) {
        rest.insert(rest.begin(), h);
        return rest;
    };
    result("arc-null-dc", "Arc", with_dc(0, quarter));
    result("arcto-null-dc", "ArcTo", with_dc(0, quarter));
    result("anglearc-null-dc", "AngleArc", {0, 11, 11, 8, f32(0), f32(90)});
    result("chord-null-dc", "Chord", with_dc(0, quarter));
    result("pie-null-dc", "Pie", with_dc(0, quarter));

    out("arcdir " + std::to_string(static_cast<i32>(call("GetArcDirection", {dc_}))));
    figure("arc-quarter", "Arc", with_dc(dc_, quarter));
    figure("arc-full", "Arc", with_dc(dc_, {2, 2, 20, 20, 20, 11, 20, 11}));
    figure("arc-wide", "Arc", with_dc(dc_, {2, 6, 22, 16, 0, 0, 0, 22}));
    figure("arcto-quarter", "ArcTo", with_dc(dc_, quarter));
    figure("chord-half", "Chord", with_dc(dc_, {2, 2, 20, 20, 20, 11, 2, 11}));
    figure("pie-quarter", "Pie", with_dc(dc_, quarter));
    figure("pie-full", "Pie", with_dc(dc_, {2, 2, 20, 20, 20, 11, 20, 11}));
    figure("anglearc-90", "AngleArc", {dc_, 11, 11, 8, f32(0), f32(90)});
    figure("anglearc-neg", "AngleArc", {dc_, 11, 11, 8, f32(45), f32(-135)});
    figure("anglearc-0", "AngleArc", {dc_, 11, 11, 8, f32(30), f32(0)});
    figure("anglearc-720", "AngleArc", {dc_, 11, 11, 8, f32(0), f32(720)});
    figure("anglearc-r0", "AngleArc", {dc_, 11, 11, 0, f32(0), f32(90)});
    result("anglearc-rneg", "AngleArc", {dc_, 11, 11, 0xFFFFFFFFu, f32(0), f32(90)});
    result("anglearc-rbig", "AngleArc", {dc_, 11, 11, 0x80000000u, f32(0), f32(90)});
    (void)call("SetArcDirection", {dc_, 2});
    figure("arc-quarter-cw", "Arc", with_dc(dc_, quarter));
    figure("arcto-quarter-cw", "ArcTo", with_dc(dc_, quarter));
    figure("pie-quarter-cw", "Pie", with_dc(dc_, quarter));
    figure("anglearc-90-cw", "AngleArc", {dc_, 11, 11, 8, f32(0), f32(90)});
    (void)call("SetArcDirection", {dc_, 1});
    figure("arc-reversed", "Arc", with_dc(dc_, {20, 20, 2, 2, 20, 11, 11, 2}));
    figure("arc-empty", "Arc", with_dc(dc_, {5, 5, 5, 20, 20, 11, 11, 2}));
    figure("chord-empty", "Chord", with_dc(dc_, {5, 5, 20, 5, 20, 11, 11, 2}));
    figure("pie-thin", "Pie", with_dc(dc_, {5, 5, 6, 20, 20, 11, 11, 2}));
    figure("arc-center-radial", "Arc", with_dc(dc_, {2, 2, 20, 20, 11, 11, 11, 2}));
    (void)call("SelectObject", {dc_, call("GetStockObject", {8})});  // NULL_PEN
    figure("pie-nullpen", "Pie", with_dc(dc_, quarter));
    (void)call("SelectObject", {dc_, call("GetStockObject", {7})});
    (void)call("SelectObject", {dc_, call("GetStockObject", {5})});  // NULL_BRUSH
    figure("chord-nullbrush", "Chord", with_dc(dc_, {2, 2, 20, 20, 20, 11, 2, 11}));
    (void)call("SelectObject", {dc_, gray});

    auto point = [&] {
        return "  " + std::to_string(static_cast<i32>(memory_.read_u32(kMem + 0x1100).value())) + "," +
               std::to_string(static_cast<i32>(memory_.read_u32(kMem + 0x1104).value()));
    };
    (void)memory_.write_u32(kMem + 0x1100, 77);
    (void)memory_.write_u32(kMem + 0x1104, 77);
    result("brushorg-default", "GetBrushOrgEx", {dc_, kMem + 0x1100});
    out(point());
    (void)call("SetBrushOrgEx", {dc_, 5, 6, 0});
    result("brushorg-set", "GetBrushOrgEx", {dc_, kMem + 0x1100});
    out(point());
    (void)call("SetBrushOrgEx", {dc_, static_cast<u32>(-3), 40, 0});
    result("brushorg-neg", "GetBrushOrgEx", {dc_, kMem + 0x1100});
    out(point());
    result("brushorg-null-pt", "GetBrushOrgEx", {dc_, 0});
    (void)memory_.write_u32(kMem + 0x1100, 77);
    (void)memory_.write_u32(kMem + 0x1104, 77);
    result("brushorg-null-dc", "GetBrushOrgEx", {0, kMem + 0x1100});
    out(point());
    (void)call("SetBrushOrgEx", {dc_, 0, 0, 0});

    // MaskBlt.
    const Handle src = static_cast<Handle>(call("CreateCompatibleDC", {0}));
    const Handle sbm = static_cast<Handle>(call("CreateCompatibleBitmap", {dc_, W, H}));
    (void)call("SelectObject", {src, sbm});
    (void)call("PatBlt", {src, 0, 0, W, H, 0x00000042});        // BLACKNESS
    (void)call("PatBlt", {src, W / 2, 0, W / 2, H, 0x00FF0062});  // WHITENESS
    for (i32 y = 0; y < H; ++y) {
        (void)memory_.write_u8(kMem + 0x4000 + y * 4 + 0, 0xFF);
        (void)memory_.write_u8(kMem + 0x4000 + y * 4 + 1, 0xF0);
        (void)memory_.write_u8(kMem + 0x4000 + y * 4 + 2, 0);
        (void)memory_.write_u8(kMem + 0x4000 + y * 4 + 3, 0);
    }
    const Handle mask = static_cast<Handle>(call("CreateBitmap", {W, H, 1, 1, kMem + 0x4000}));
    const Handle color_mask = static_cast<Handle>(call("CreateCompatibleBitmap", {dc_, W, H}));
    const Handle small_mask = static_cast<Handle>(call("CreateBitmap", {8, 8, 1, 1, kMem + 0x4000}));
    auto rop4 = [](u32 fore, u32 back) { return ((back << 8) & 0xFF000000u) | fore; };
    constexpr u32 SRCCOPY = 0x00CC0020, BLACKNESS = 0x00000042, PATCOPY = 0x00F00021, SRCINVERT = 0x00660046,
                  DSTINVERT = 0x00550009;
    auto mb = [&](const std::string& label, Handle d, i32 x, i32 y, i32 w, i32 h, Handle s, i32 sx, i32 sy, Handle m,
                  i32 mx, i32 my, u32 rop) {
        result(label, "MaskBlt",
               {d, static_cast<u32>(x), static_cast<u32>(y), static_cast<u32>(w), static_cast<u32>(h), s,
                static_cast<u32>(sx), static_cast<u32>(sy), m, static_cast<u32>(mx), static_cast<u32>(my), rop});
    };
    clear();
    mb("maskblt-src-nop", dc_, 0, 0, W, H, src, 0, 0, mask, 0, 0, rop4(SRCCOPY, 0x00AA0029));
    dump("maskblt-src-nop");
    clear();
    mb("maskblt-src-black", dc_, 0, 0, W, H, src, 0, 0, mask, 0, 0, rop4(SRCCOPY, BLACKNESS));
    dump("maskblt-src-black");
    clear();
    mb("maskblt-offset", dc_, 4, 2, 12, 12, src, 6, 0, mask, 4, 0, rop4(SRCCOPY, PATCOPY));
    dump("maskblt-offset");
    clear();
    mb("maskblt-null-mask", dc_, 0, 0, W, H, src, 0, 0, 0, 0, 0, rop4(SRCCOPY, BLACKNESS));
    dump("maskblt-null-mask");
    clear();
    mb("maskblt-color-mask", dc_, 0, 0, W, H, src, 0, 0, color_mask, 0, 0, rop4(SRCCOPY, BLACKNESS));
    mb("maskblt-small-mask", dc_, 0, 0, W, H, src, 0, 0, small_mask, 0, 0, rop4(SRCCOPY, BLACKNESS));
    mb("maskblt-mask-offset-out", dc_, 0, 0, W, H, src, 0, 0, mask, 4, 0, rop4(SRCCOPY, BLACKNESS));
    mb("maskblt-mask-negative", dc_, 0, 0, 4, 4, src, 0, 0, mask, -1, 0, rop4(SRCCOPY, BLACKNESS));
    mb("maskblt-small-mask-fits", dc_, 0, 0, 8, 8, src, 0, 0, small_mask, 0, 0, rop4(SRCCOPY, BLACKNESS));
    dump("maskblt-small-mask-fits");
    clear();
    mb("maskblt-nosrc-pat", dc_, 0, 0, W, H, 0, 0, 0, mask, 0, 0, rop4(PATCOPY, BLACKNESS));
    dump("maskblt-nosrc-pat");
    clear();
    mb("maskblt-needsrc-null", dc_, 0, 0, W, H, 0, 0, 0, mask, 0, 0, rop4(SRCCOPY, BLACKNESS));
    mb("maskblt-needsrc-null-nomask", dc_, 0, 0, W, H, 0, 0, 0, 0, 0, 0, SRCCOPY);
    mb("maskblt-null-dest", 0, 0, 0, W, H, src, 0, 0, mask, 0, 0, rop4(SRCCOPY, BLACKNESS));
    mb("maskblt-bad-mask-handle", dc_, 0, 0, W, H, src, 0, 0, gray, 0, 0, rop4(SRCCOPY, BLACKNESS));
    mb("maskblt-zero-size", dc_, 0, 0, 0, 0, src, 0, 0, mask, 0, 0, rop4(SRCCOPY, BLACKNESS));
    mb("maskblt-negative-size", dc_, 0, 0, -4, 4, src, 0, 0, mask, 0, 0, rop4(SRCCOPY, BLACKNESS));
    clear();
    mb("maskblt-low-word", dc_, 0, 0, W, H, src, 0, 0, mask, 0, 0, rop4(SRCCOPY, BLACKNESS) | 0xFFFF);
    dump("maskblt-low-word");
    clear();
    mb("maskblt-same", dc_, 0, 0, W, H, src, 0, 0, color_mask, 0, 0, rop4(SRCCOPY, SRCCOPY));
    dump("maskblt-same");
    clear();
    mb("maskblt-invert", dc_, 0, 0, W, H, src, 0, 0, mask, 0, 0, rop4(SRCINVERT, DSTINVERT));
    dump("maskblt-invert");
    return lines_;
}

std::vector<std::string> expected_lines(const char* file) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + file);
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

/// "black=N gray=M other=K box=l,t,r,b" of a pixels line.
struct Coverage {
    int black = 0, gray = 0, other = 0, l = 0, t = 0, r = 0, b = 0;
    std::string rows;
};
Coverage parse_coverage(const std::string& line) {
    Coverage c;
    const auto at = line.find(" black=");
    std::sscanf(line.c_str() + at, " black=%d gray=%d other=%d box=%d,%d,%d,%d", &c.black, &c.gray, &c.other, &c.l,
                &c.t, &c.r, &c.b);
    c.rows = line.substr(line.find(" rows") + 5);
    return c;
}

void compare(bool wide, const char* file) {
    SCOPED_TRACE(wide ? "x64" : "x86");
    GdiArcProbe probe(wide);
    const auto got = probe.run();
    const auto want = expected_lines(file);
    ASSERT_FALSE(want.empty()) << file;
    ASSERT_EQ(got.size(), want.size());
    for (usize i = 0; i < want.size(); ++i) {
        const std::string& w = want[i];
        const std::string& g = got[i];
        if (w.rfind("pixels ", 0) == 0 && w.find("pixels maskblt-") != 0) {
            // Figures: the pen and brush land on the same pixels to within a
            // pixel of each edge.
            const Coverage cw = parse_coverage(w), cg = parse_coverage(g);
            EXPECT_EQ(g.substr(0, g.find(" black=")), w.substr(0, w.find(" black=")));
            EXPECT_EQ(cg.other, 0) << g;
            EXPECT_NEAR(cg.black + cg.gray, cw.black + cw.gray, std::max(4, (cw.black + cw.gray) / 6)) << g << "\n" << w;
            EXPECT_EQ(cg.gray > 0, cw.gray > 0) << g << "\n" << w;
            EXPECT_EQ(cg.black > 0, cw.black > 0) << g << "\n" << w;
            if (cw.black + cw.gray > 0) {
                EXPECT_LE(std::abs(cg.l - cw.l), 1) << g << "\n" << w;
                EXPECT_LE(std::abs(cg.t - cw.t), 1) << g << "\n" << w;
                EXPECT_LE(std::abs(cg.r - cw.r), 1) << g << "\n" << w;
                EXPECT_LE(std::abs(cg.b - cw.b), 1) << g << "\n" << w;
            }
            continue;
        }
        EXPECT_EQ(g, w);
    }
}

}  // namespace

TEST(GdiArcsMaskBlt, MatchesWindowsX64) { compare(true, "gdi_arc_maskblt_probe64.expected"); }
TEST(GdiArcsMaskBlt, MatchesWindowsX86) { compare(false, "gdi_arc_maskblt_probe32.expected"); }
