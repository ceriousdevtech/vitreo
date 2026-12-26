// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_rtl_bitmap.cpp
/// @brief Replays tools/oracle_probe/rtl_bitmap/rtl_bitmap_probe{32,64}.expected
///        (every call's inputs and Windows' results) against rtl_bitmap.

#include <gtest/gtest.h>

#include "winapi/system/ntdll/rtl_bitmap.hpp"

#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>

using namespace vitreo;
using namespace vitreo::winapi::rtl_bitmap;

namespace {

std::map<std::string, std::string> fields(const std::string& line) {
    std::map<std::string, std::string> out;
    std::stringstream ss(line);
    std::string tok;
    ss >> tok;
    out["op"] = tok;
    while (ss >> tok) {
        const usize eq = tok.find('=');
        if (eq != std::string::npos) out[tok.substr(0, eq)] = tok.substr(eq + 1);
    }
    return out;
}

std::vector<u32> words_of(const std::string& hex) {
    std::vector<u32> w;
    std::stringstream ss(hex);
    for (std::string part; std::getline(ss, part, '.');) w.push_back(static_cast<u32>(std::stoul(part, nullptr, 16)));
    return w;
}

std::string hex_of(const std::vector<u32>& w) {
    std::string s;
    for (usize i = 0; i < w.size(); ++i) {
        char b[12];
        std::snprintf(b, sizeof b, "%s%08x", i ? "." : "", w[i]);
        s += b;
    }
    return s;
}

void replay(const char* file) {
    std::ifstream in(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/rtl_bitmap/" + file);
    ASSERT_TRUE(in) << file;
    usize cases = 0;
    for (std::string line; std::getline(in, line);) {
        auto f = fields(line);
        const std::string& op = f["op"];
        if (op == "layout" || op == "layoutex" || op.rfind("exports", 0) == 0 || op.rfind("exit", 0) == 0 ||
            op == "ExLengthCurrentClearRunForward" || op == "ExLengthCurrentClearRunBackward")
            continue;   // the length probe below measures these with their third argument
        SCOPED_TRACE(line);
        if (op == "Bit") {
            const u64 v = std::stoull(f["value"], nullptr, 16);
            EXPECT_EQ(std::to_string(find_least_significant_bit(v)), f["lsb"]);
            EXPECT_EQ(std::to_string(find_most_significant_bit(v)), f["msb"]);
            continue;
        }
        ++cases;
        std::vector<u32> buf = words_of(f["buf"]);
        Bitmap b;
        b.size = static_cast<u32>(std::stoul(f["size"]));
        const u32 words = (b.size + 31) / 32;
        b.words.assign(buf.begin(), buf.begin() + words);
        const u32 a = static_cast<u32>(std::stoul(f["a"])), bb = static_cast<u32>(std::stoul(f["b"]));
        u64 r = 0;
        u32 o = 0;
        if (op == "FindClearRuns") {
            const auto runs = find_clear_runs(b, a, bb != 0);
            EXPECT_EQ(std::to_string(runs.size()), f["r"]);
            std::string text;
            for (usize k = 0; k < 5; ++k) {
                char t[24];
                if (k < runs.size()) std::snprintf(t, sizeof t, "%x:%x,", runs[k].start, runs[k].length);
                else std::snprintf(t, sizeof t, "eeeeeeee:eeeeeeee,");
                text += t;
            }
            EXPECT_EQ(text, f["runs"]);
            continue;
        }
        u32 out = 0xEEEEEEEEu;
        if (op == "ClearAllBits") clear_all(b);
        else if (op == "SetAllBits") set_all(b);
        else if (op == "NumberOfClearBits") r = number_of_clear_bits(b);
        else if (op == "NumberOfSetBits") r = number_of_set_bits(b);
        else if (op == "ClearBit") b.put(a, false);
        else if (op == "SetBit") b.put(a, true);
        else if (op == "TestBit") r = b.test(a);
        else if (op == "ClearBits") clear_bits(b, a, bb);
        else if (op == "SetBits") set_bits(b, a, bb);
        else if (op == "AreBitsClear") r = are_bits_clear(b, a, bb);
        else if (op == "AreBitsSet") r = are_bits_set(b, a, bb);
        else if (op == "FindClearBits") r = find_clear_bits(b, a, bb);
        else if (op == "FindSetBits") r = find_set_bits(b, a, bb);
        else if (op == "FindClearBitsAndSet") r = find_clear_bits_and_set(b, a, bb);
        else if (op == "FindSetBitsAndClear") r = find_set_bits_and_clear(b, a, bb);
        else if (op == "FindLongestRunClear") { r = find_longest_run_clear(b, out); o = out; }
        else if (op == "FindNextForwardRunClear") { r = find_next_forward_run_clear(b, a, out); o = out; }
        else if (op == "FindLastBackwardRunClear") { r = find_last_backward_run_clear(b, a, out); o = out; }
        else if (op == "NumberOfSetBitsInRange") r = number_of_bits_in_range(b, a, bb, true);
        else if (op == "NumberOfClearBitsInRange") r = number_of_bits_in_range(b, a, bb, false);
        else if (op == "InterlockedSetBitRun") set_bits(b, a, bb);
        else if (op == "InterlockedClearBitRun" || op == "ExInterlockedClearBitRun") clear_bits(b, a, bb);
        else if (op == "CopyBitMap" || op == "ExtractBitMap") {
            Bitmap dst;
            dst.size = bb;
            std::vector<u32> dbuf = words_of(f["dst"]);
            dst.words.assign(dbuf.begin(), dbuf.begin() + (bb + 31) / 32);
            if (op == "CopyBitMap") copy_bitmap(b, dst, a);
            else extract_bitmap(b, dst, a, static_cast<u32>(std::stoul(f["c"])));
            std::copy(dst.words.begin(), dst.words.end(), dbuf.begin());
            EXPECT_EQ(hex_of(dbuf), f["after"]);
            continue;
        }
        else if (op.rfind("Ex", 0) == 0) {
            const std::string base = op.substr(2);
            const u64 not_found = ~0ull;
            const auto wide = [&](u32 v) -> u64 { return v == kNotFound ? not_found : v; };
            u64 rx = 0;
            if (base == "ClearAllBits") clear_all(b);
            else if (base == "SetAllBits") set_all(b);
            else if (base == "ClearBit") b.put(a, false);
            else if (base == "SetBit") b.put(a, true);
            else if (base == "TestBit") rx = b.test(a);
            else if (base == "ClearBits") clear_bits(b, a, bb);
            else if (base == "SetBits") set_bits(b, a, bb);
            else if (base == "AreBitsClear") rx = are_bits_clear(b, a, bb);
            else if (base == "FindClearBits") rx = wide(find_clear_bits(b, a, bb));
            else if (base == "FindSetBits") rx = wide(find_set_bits(b, a, bb));
            else if (base == "FindClearBitsAndSet") rx = wide(find_clear_bits_and_set(b, a, bb));
            else if (base == "FindSetBitsAndClear") rx = wide(find_set_bits_and_clear(b, a, bb));
            else if (base == "NumberOfClearBits") rx = number_of_clear_bits(b);
            else if (base == "NumberOfSetBits") rx = number_of_set_bits(b);
            else { ADD_FAILURE() << "unknown op " << op; continue; }
            EXPECT_EQ(std::to_string(rx), f["r"]);
            std::copy(b.words.begin(), b.words.end(), buf.begin());
            EXPECT_EQ(hex_of(buf), f["after"]);
            continue;
        }
        else { ADD_FAILURE() << "unknown op " << op; continue; }
        EXPECT_EQ(std::to_string(r), f["r"]);
        if (op.rfind("Find", 0) == 0 && op.find("Run") != std::string::npos)
            EXPECT_EQ(std::to_string(o), f["o"]);
        std::copy(b.words.begin(), b.words.end(), buf.begin());
        EXPECT_EQ(hex_of(buf), f["after"]);
    }
    EXPECT_GT(cases, 1000u);
}

}  // namespace

TEST(RtlBitmap, MatchesWindowsX64) { replay("rtl_bitmap_probe64.expected"); }
TEST(RtlBitmap, UndocumentedFormsMatchWindowsX64) { replay("rtl_bitmap_extra_probe64.expected"); }
TEST(RtlBitmap, UndocumentedFormsMatchWindowsX86) { replay("rtl_bitmap_extra_probe32.expected"); }

// RtlLengthCurrentClearRun{Forward,Backward}Ex(bitmap, From, Limit) over the
// probe's fixed 128-bit map (From within the map; past it Windows reads
// beyond the buffer).
TEST(RtlBitmap, LengthCurrentClearRunMatchesWindows) {
    Bitmap b;
    b.size = 128;
    const u64 w0 = (1ull << 10) | (((1ull << 23) - 1) << 41), w1 = ((1ull << 28) - 1) << 36;
    b.words = {static_cast<u32>(w0), static_cast<u32>(w0 >> 32), static_cast<u32>(w1), static_cast<u32>(w1 >> 32)};
    std::ifstream in(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/rtl_bitmap/rtl_bitmap_length_probe.expected");
    ASSERT_TRUE(in);
    usize n = 0;
    for (std::string line; std::getline(in, line);) {
        unsigned long long from, limit, fwd, back;
        if (std::sscanf(line.c_str(), "from=%llu limit=%llu fwd=%llu back=%llu", &from, &limit, &fwd, &back) != 4) continue;
        if (from >= b.size) continue;
        SCOPED_TRACE(line);
        ++n;
        EXPECT_EQ(length_current_clear_run_forward(b, from, limit), fwd);
        EXPECT_EQ(length_current_clear_run_backward(b, from, limit), back);
    }
    EXPECT_GT(n, 60u);
}
TEST(RtlBitmap, MatchesWindowsX86) { replay("rtl_bitmap_probe32.expected"); }
