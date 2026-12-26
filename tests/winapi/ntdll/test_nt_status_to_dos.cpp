// rtl_nt_status_to_dos_error replayed against the Windows recordings:
// tests/oracle_data/nt_status_to_dos_probe{32,64}.expected (named statuses,
// "<status> RtlNtStatusToDosError=<n> NoTeb=<n> ...") and
// tests/oracle_data/nt_status_to_dos_sweep{32,64}.expected (every 32-bit
// input as runs; inputs outside every run give 317), and
// tests/oracle_data/overlapped_status_probe{32,64}.expected (GetOverlappedResult's
// last error for each OVERLAPPED.Internal status is the same mapping).

#include <gtest/gtest.h>

#include "winapi/system/ntdll/error/nt_status_to_dos.hpp"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using vitreo::u32;
using vitreo::u64;
using vitreo::usize;
using vitreo::winapi::rtl_nt_status_to_dos_error;

std::vector<std::string> lines(const char* name) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + name);
    std::vector<std::string> out;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line[0] != '#') out.push_back(line);
    }
    return out;
}

u32 expected_for_run(const std::string& kind, u32 status) {
    if (kind == "low16") return status & 0xFFFFu;
    if (kind == "identity") return status;
    return static_cast<u32>(std::stoul(kind));
}

void check_sweep(const char* name) {
    const auto rows = lines(name);
    ASSERT_GT(rows.size(), 1000u) << name;
    u64 next_uncovered = 0;
    usize runs = 0;
    for (const auto& line : rows) {
        std::istringstream fields(line);
        std::string first_text, last_text, kind;
        if (!(fields >> first_text >> last_text >> kind) || first_text.size() != 8) continue;
        const u32 first = static_cast<u32>(std::stoul(first_text, nullptr, 16));
        const u32 last = static_cast<u32>(std::stoul(last_text, nullptr, 16));
        ++runs;
        if (first > next_uncovered) {
            EXPECT_EQ(rtl_nt_status_to_dos_error(static_cast<u32>(next_uncovered)), 317u) << line;
            EXPECT_EQ(rtl_nt_status_to_dos_error(first - 1), 317u) << line;
        }
        const u32 mid = first + (last - first) / 2;
        for (const u32 s : {first, mid, last}) {
            EXPECT_EQ(rtl_nt_status_to_dos_error(s), expected_for_run(kind, s))
                << name << " " << line << " at " << std::hex << s;
        }
        next_uncovered = u64{last} + 1;
    }
    EXPECT_GT(runs, 5000u) << name;
    if (next_uncovered <= 0xFFFFFFFFu) {
        EXPECT_EQ(rtl_nt_status_to_dos_error(0xFFFFFFFFu), 317u);
    }
}

void check_named(const char* name) {
    const auto rows = lines(name);
    usize checked = 0;
    for (const auto& line : rows) {
        unsigned status = 0, dos = 0, no_teb = 0;
        if (std::sscanf(line.c_str(), "%8x RtlNtStatusToDosError=%u NoTeb=%u", &status, &dos, &no_teb) != 3) {
            continue;
        }
        EXPECT_EQ(rtl_nt_status_to_dos_error(status), dos) << name << " " << line;
        EXPECT_EQ(dos, no_teb) << name << " " << line;
        ++checked;
    }
    EXPECT_GT(checked, 1900u) << name;
}

void check_overlapped(const char* name) {
    usize checked = 0;
    for (const auto& line : lines(name)) {
        unsigned status = 0, ok = 0;
        unsigned long gle = 0;
        if (std::sscanf(line.c_str(), "%8x ok=%u gle=%lu", &status, &ok, &gle) != 3) continue;
        if (status == 0x103u) continue;  // STATUS_PENDING: ERROR_IO_INCOMPLETE, not a mapping
        EXPECT_EQ(rtl_nt_status_to_dos_error(status), static_cast<u32>(gle)) << name << " " << line;
        ++checked;
    }
    EXPECT_GT(checked, 20u) << name;
}

TEST(NtStatusToDos, MatchesGetOverlappedResultX64) { check_overlapped("overlapped_status_probe64.expected"); }
TEST(NtStatusToDos, MatchesGetOverlappedResultX86) { check_overlapped("overlapped_status_probe32.expected"); }
TEST(NtStatusToDos, MatchesWindowsSweepX64) { check_sweep("nt_status_to_dos_sweep64.expected"); }
TEST(NtStatusToDos, MatchesWindowsSweepX86) { check_sweep("nt_status_to_dos_sweep32.expected"); }
TEST(NtStatusToDos, MatchesWindowsNamedStatusesX64) { check_named("nt_status_to_dos_probe64.expected"); }
TEST(NtStatusToDos, MatchesWindowsNamedStatusesX86) { check_named("nt_status_to_dos_probe32.expected"); }

} // namespace
