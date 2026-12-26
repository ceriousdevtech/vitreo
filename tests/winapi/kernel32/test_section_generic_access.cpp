/// @file test_section_generic_access.cpp
/// @brief Section handle access rights through DuplicateHandle and
///        OpenFileMappingW against
///        tests/oracle_data/section_generic_access.{x86,x64}.expected
///        (tools/oracle_probe/section_generic_access_probe.c, Windows 11):
///        generic rights map through the section GENERIC_MAPPING, reserved
///        bits are denied, MAXIMUM_ALLOWED grants nothing on a duplicate and
///        SECTION_ALL_ACCESS on an open, SYNCHRONIZE is denied by a named
///        section's DACL and granted on an unnamed one.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/system/ntdll/vm/file_mapping.hpp>

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#ifndef VITREO_ORACLE_PROBE_DIR
#define VITREO_ORACLE_PROBE_DIR "tests/oracle_data"
#endif

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr Handle kInvalidFile = FILE_MAPPING_INVALID_FILE;

struct Row {
    std::string kind;   // dup.rw / anondup.rw / open
    u32 desired = 0;
    bool ok = false;
    u32 granted = 0;
    u32 error = 0;
};

std::vector<Row> rows(const char* bits) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/section_generic_access." + bits + ".expected");
    std::vector<Row> out;
    std::string line;
    while (std::getline(in, line)) {
        for (const char* kind : {"dup.rw.", "anondup.rw.", "open."}) {
            if (line.rfind(kind, 0) != 0) continue;
            Row r;
            r.kind = std::string(kind, std::strlen(kind) - 1);
            r.desired = static_cast<u32>(std::strtoul(line.c_str() + std::strlen(kind), nullptr, 16));
            r.ok = line.find(" granted=") != std::string::npos;
            if (r.ok) r.granted = static_cast<u32>(std::strtoul(line.c_str() + line.find("granted=") + 8, nullptr, 16));
            else r.error = static_cast<u32>(std::strtoul(line.c_str() + line.find("err=") + 4, nullptr, 10));
            out.push_back(r);
        }
    }
    return out;
}

class SectionGenericAccess : public ::testing::TestWithParam<const char*> {};

TEST_P(SectionGenericAccess, MatchesWindows) {
    const auto expected = rows(GetParam());
    ASSERT_GE(expected.size(), 60u);
    GuestMemory memory;
    HandleTable handles;
    FileMappingManager mgr(handles, memory);
    const Handle named = mgr.create_file_mapping(kInvalidFile, 0x04, 0x10000, "Local\\vitreo_section_access_probe");
    const Handle unnamed = mgr.create_file_mapping(kInvalidFile, 0x04, 0x10000, "");
    ASSERT_NE(named, NULL_HANDLE);
    ASSERT_NE(unnamed, NULL_HANDLE);
    for (const Row& r : expected) {
        set_last_error(0xdeadbeef);
        Handle h = NULL_HANDLE;
        if (r.kind == "open") h = mgr.open_file_mapping(r.desired, "Local\\vitreo_section_access_probe");
        else h = mgr.duplicate_handle(r.kind == "dup.rw" ? named : unnamed, 0, r.desired);
        const std::string what = r.kind + " " + std::to_string(r.desired);
        ASSERT_EQ(h != NULL_HANDLE, r.ok) << what;
        if (r.ok) {
            EXPECT_EQ(handles.get_access(h), r.granted) << what;
        } else {
            EXPECT_EQ(get_last_error(), r.error) << what;
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, SectionGenericAccess, ::testing::Values("x86", "x64"),
                         [](const auto& info) { return std::string(info.param); });

}  // namespace
