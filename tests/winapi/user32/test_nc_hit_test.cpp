/// @file test_nc_hit_test.cpp
/// @brief DefWindowProc's WM_NCHITTEST geometry replayed against Windows.
///
/// tests/oracle_data/nchittest_probe{32,64}.expected
/// (tools/oracle_probe/nchittest_probe.c) holds the answer at every point of
/// windows with representative styles, measured on USER's own frame at 96 DPI
/// with that machine's metrics, which the file records. The replay lays the
/// same windows out with those metrics; DefWindowProc itself uses Vitreo's
/// (nc_metrics.hpp), whose caption is taller.

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include <vitreo/common.hpp>
#include "winapi/user32/windows/nc_hit_test.hpp"

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

struct OracleCase {
    std::string name;
    NcHitWindow window;
    std::vector<std::string> rows;
};

struct Oracle {
    NcHitMetrics metrics;
    std::vector<OracleCase> cases;
};

bool read_metric(const std::string& line, NcHitMetrics& m) {
    struct Field { const char* format; i32 NcHitMetrics::*member; };
    static const Field fields[] = {
        {"cycaption=%d", &NcHitMetrics::caption},
        {"cysmcaption=%d", &NcHitMetrics::small_caption},
        {"cxsize=%d", &NcHitMetrics::button_width},
        {"cysize=%d", &NcHitMetrics::button_height},
        {"cxsmsize=%d", &NcHitMetrics::small_button_width},
        {"cymenu=%d", &NcHitMetrics::menu},
        {"cxvscroll=%d", &NcHitMetrics::vscroll},
        {"cyhscroll=%d", &NcHitMetrics::hscroll},
    };
    for (const Field& f : fields) {
        int v = 0;
        if (std::sscanf(line.c_str(), f.format, &v) == 1) {
            m.*f.member = v;
            return true;
        }
    }
    return false;
}

Oracle load(const char* file) {
    Oracle o;
    std::ifstream in(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/" + file);
    std::string line;
    while (std::getline(in, line)) {
        char name[64] = {};
        unsigned style = 0, ex = 0;
        int menu = 0, icon = 0, w = 0, h = 0, cx = 0, cy = 0, cw = 0, ch = 0;
        if (read_metric(line, o.metrics)) continue;
        if (std::sscanf(line.c_str(), "== %63s style=%x ex=%x menu=%d icon=%d", name, &style, &ex,
                        &menu, &icon) == 5) {
            OracleCase c;
            c.name = name;
            c.window.style = style;
            c.window.ex_style = ex;
            c.window.has_menu = menu != 0;
            c.window.has_icon = icon != 0;
            o.cases.push_back(c);
        } else if (!o.cases.empty() &&
                   std::sscanf(line.c_str(), "  window %dx%d client at (%d,%d) %dx%d", &w, &h, &cx,
                               &cy, &cw, &ch) == 6) {
            NcHitWindow& win = o.cases.back().window;
            // ClientToScreen of a mirrored window names the client's right edge.
            if (win.ex_style & nc_metrics::kWsExLayoutRtl) cx -= cw;
            win.width = w;
            win.height = h;
            win.client_left = cx;
            win.client_top = cy;
            win.client_right = cx + cw;
            win.client_bottom = cy + ch;
        } else if (!o.cases.empty() && line.rfind("  y ", 0) == 0) {
            o.cases.back().rows.push_back(line);
        }
    }
    return o;
}

/// Every point of every row; returns the mismatches (at most a few per case).
std::vector<std::string> replay(const Oracle& o, usize& points) {
    std::vector<std::string> bad;
    for (const OracleCase& c : o.cases) {
        usize case_bad = 0;
        for (const std::string& row : c.rows) {
            int y0 = 0, y1 = 0, used = 0;
            if (std::sscanf(row.c_str(), "  y %d-%d:%n", &y0, &y1, &used) != 2) {
                bad.push_back(c.name + ": unparsed " + row);
                continue;
            }
            for (int y = y0; y <= y1; ++y) {
                const char* p = row.c_str() + used;
                int x0 = 0, x1 = 0, code = 0, n = 0;
                while (std::sscanf(p, " %d-%d:%d%n", &x0, &x1, &code, &n) == 3) {
                    p += n;
                    for (int x = x0; x <= x1; ++x, ++points) {
                        const u64 got = nc_hit_test(c.window, o.metrics, x, y);
                        if (got != static_cast<u64>(static_cast<i64>(code)) && case_bad++ < 4) {
                            bad.push_back(c.name + " (" + std::to_string(x) + "," +
                                          std::to_string(y) + "): want " + std::to_string(code) +
                                          " got " + std::to_string(static_cast<i64>(got)));
                        }
                    }
                }
            }
        }
    }
    return bad;
}

void expect_oracle(const char* file) {
    const Oracle o = load(file);
    ASSERT_GE(o.cases.size(), 30u) << file;
    EXPECT_EQ(o.metrics.caption, 23);
    EXPECT_EQ(o.metrics.button_width, 22);
    usize points = 0;
    const std::vector<std::string> bad = replay(o, points);
    EXPECT_GT(points, 1'000'000u);
    for (const std::string& b : bad) ADD_FAILURE() << file << ": " << b;
}

} // namespace

TEST(NcHitTest, MatchesWindowsUserFrameX64) { expect_oracle("nchittest_probe64.expected"); }

TEST(NcHitTest, MatchesWindowsUserFrameX86) { expect_oracle("nchittest_probe32.expected"); }

// With Vitreo's metrics the bands move with SM_CYCAPTION (30) and SM_CXSIZE
// (36); the edges measured relative to them stay where Windows puts them.
TEST(NcHitTest, VitreoMetricsKeepTheMeasuredLayout) {
    const NcHitMetrics m;
    NcHitWindow w;
    w.width = 300;
    w.height = 200;
    w.style = 0x14CF0000u;  // WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPSIBLINGS
    w.ex_style = 0x100u;    // WS_EX_WINDOWEDGE
    w.client_left = 8;
    w.client_top = 8 + m.caption;
    w.client_right = 292;
    w.client_bottom = 192;
    const i32 cap = 8 + m.caption - 1;  // last caption row
    EXPECT_EQ(nc_hit_test(w, m, 8, cap), HT::SYSMENU);
    EXPECT_EQ(nc_hit_test(w, m, 8 + m.button_height, cap), HT::CAPTION);
    EXPECT_EQ(nc_hit_test(w, m, 291, 8), HT::CLOSE);
    EXPECT_EQ(nc_hit_test(w, m, 292 - m.button_width, 8), HT::CLOSE);
    EXPECT_EQ(nc_hit_test(w, m, 291 - m.button_width, 8), HT::MAXBUTTON);
    EXPECT_EQ(nc_hit_test(w, m, 292 - 3 * m.button_width, 8), HT::MINBUTTON);
    EXPECT_EQ(nc_hit_test(w, m, 291 - 3 * m.button_width, 8), HT::CAPTION);
    EXPECT_EQ(nc_hit_test(w, m, 150, cap + 1), HT::CLIENT);
    EXPECT_EQ(nc_hit_test(w, m, 0, 8 + m.button_height - 1), HT::TOPLEFT);
    EXPECT_EQ(nc_hit_test(w, m, 0, 8 + m.button_height), HT::LEFT);
    EXPECT_EQ(nc_hit_test(w, m, 300, 100), HT::NOWHERE);
}
