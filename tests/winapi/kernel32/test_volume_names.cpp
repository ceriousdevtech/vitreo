/// @file test_volume_names.cpp
/// @brief Volume GUID paths: GetVolumeNameForVolumeMountPointA/W,
///        GetVolumePathNamesForVolumeNameA/W, FindFirst/NextVolumeA/W,
///        FindVolumeClose, and the GUID root in GetVolumeInformationA/W,
///        GetVolumePathNameW and CreateFileW, called through the exports on
///        both ABIs.
///
/// Form and buffer rules are from Microsoft Learn (Naming a Volume and each
/// API's page); the success last error is last_error_on_success_probe.
/// Rows marked "needs an oracle row" are the documented failure value with
/// an error Learn does not name.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "capsule/vfs/host_filesystem.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/filesystem/file_exports.hpp"
#include "winapi/kernel32/filesystem/file_ops.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/system/sysinfo.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/object/handle.hpp"

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <unistd.h>
#include <utility>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kStack = 0x1F000;
constexpr GuestAddr kBuf = 0x20000;
constexpr GuestAddr kStr = 0x28000;
constexpr GuestAddr kCell = 0x2A000;
constexpr GuestAddr kBuf2 = 0x2C000;
constexpr u32 kPre = 0x13572468;
constexpr u32 kGenericRead = 0x80000000u;
constexpr u32 kOpenExisting = 3;
constexpr usize kGuidPathChars = 49;  // "\\?\Volume{8-4-4-4-12}\"

struct Drives {
    std::string c;
    std::string d;
    Drives() {
        char c_tmpl[] = "/tmp/vitreo_volc_XXXXXX";
        char d_tmpl[] = "/tmp/vitreo_vold_XXXXXX";
        c = ::mkdtemp(c_tmpl);
        d = ::mkdtemp(d_tmpl);
        std::ofstream(c + "/file.txt") << "x";
        std::filesystem::create_directory(c + "/dir");
    }
    ~Drives() {
        std::error_code ec;
        std::filesystem::remove_all(c, ec);
        std::filesystem::remove_all(d, ec);
    }
};

struct Harness {
    GuestMemory memory;
    capsule::Vfs vfs;
    HandleTable handles;
    std::unique_ptr<FileManager> files;  // outlives k32: its destructor shuts down HID I/O
    FileSearchManager search;
    FileOpsManager ops{memory, vfs};
    Kernel32ExtManager k32{memory, vfs};
    NtdllExtManager ntdll;
    SysInfoManager sysinfo{&memory};
    DllExports exports;
    cpu::CpuState cpu;
    Marshaler m{memory};
    bool x64;

    Harness(bool is64, const Drives& drives) : x64(is64) {
        EXPECT_TRUE(memory.map_region(0x10000, 0x20000, MemoryProtection::ReadWrite).is_ok());
        EXPECT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(drives.c)).is_ok());
        EXPECT_TRUE(vfs.mount_drive('D', std::make_unique<capsule::HostFileSystem>(drives.d)).is_ok());
        files = std::make_unique<FileManager>(vfs, handles, memory);
        handles.set_close_callback([this](Handle handle, HandleType type, void* object) {
            return files->on_handle_close(handle, type, object);
        });
        k32.set_handle_table(&handles);
        k32.set_file_manager(files.get());
        search.set_vfs(&vfs);
        k32.set_file_search_manager(&search);
        ntdll.set_vfs(&vfs);
        ntdll.set_handle_table(&handles);
        ntdll.set_file_manager(files.get());
        sysinfo.set_vfs(&vfs);
        merge(create_kernel32_ext_thunks(k32));
        merge(create_sysinfo_thunks(sysinfo));
        merge(make_file_exports(*files));
        merge(create_file_ops_thunks(ops));
        merge(create_file_search_thunks(search));
        merge(make_ntdll_ext_exports(ntdll));
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(kStack);
        m.attach_cpu(cpu);
    }

    ~Harness() { handles.set_close_callback(nullptr); }

    /// The handlers point at the table's keepalive objects, so they move too.
    void merge(DllExports table) {
        for (auto& e : table.entries) exports.entries.push_back(std::move(e));
        for (auto& k : table.keepalive) exports.keepalive.push_back(std::move(k));
    }

    u64 call(const char* name, std::initializer_list<u64> args) {
        usize i = 0;
        for (u64 a : args) {
            if (x64) {
                switch (i) {
                    case 0: cpu.gpr.rcx = a; break;
                    case 1: cpu.gpr.rdx = a; break;
                    case 2: cpu.gpr.r8 = a; break;
                    case 3: cpu.gpr.r9 = a; break;
                    default: EXPECT_TRUE(memory.write_u64(kStack + 8 * (i + 1), a).is_ok());
                }
            } else {
                EXPECT_TRUE(memory.write_u32(kStack + 4 + 4 * i, static_cast<u32>(a)).is_ok());
            }
            ++i;
        }
        cpu.gpr.rax = 0xDEADBEEFDEADBEEFull;
        const ExportEntry* found = nullptr;
        for (const auto& e : exports.entries) if (e.name == name) found = &e;
        EXPECT_NE(found, nullptr) << name;
        if (found) found->handler(m);
        return x64 ? cpu.gpr.rax : static_cast<u32>(cpu.gpr.rax);
    }
    u64 invalid_handle() const { return x64 ? ~0ull : 0xFFFFFFFFull; }
    void pre() { set_last_error(kPre); }
    u32 le() const { return get_last_error(); }
    void put_w(GuestAddr at, const std::string& s) {
        for (usize i = 0; i <= s.size(); ++i) (void)memory.write_u16(at + 2 * i, i < s.size() ? static_cast<u8>(s[i]) : 0);
    }
    void put_a(GuestAddr at, const std::string& s) {
        for (usize i = 0; i <= s.size(); ++i) (void)memory.write_u8(at + i, i < s.size() ? static_cast<u8>(s[i]) : 0);
    }
    std::string get_w(GuestAddr at, usize max = 4096) {
        std::string s;
        for (usize i = 0; i < max; ++i) { const u16 u = memory.read_u16(at + 2 * i).value_or(0); if (!u) break; s.push_back(static_cast<char>(u)); }
        return s;
    }
    std::string get_a(GuestAddr at) {
        std::string s;
        for (usize i = 0; i < 4096; ++i) { const u8 c = memory.read_u8(at + i).value_or(0); if (!c) break; s.push_back(static_cast<char>(c)); }
        return s;
    }
    void fill(GuestAddr at, usize bytes) {
        for (usize i = 0; i < bytes; ++i) (void)memory.write_u8(at + i, 0xCC);
    }
    /// GetVolumeNameForVolumeMountPointW(@p point), or "" on failure.
    std::string volume_name(const std::string& point) {
        put_w(kStr, point);
        if (call("GetVolumeNameForVolumeMountPointW", {kStr, kBuf, 64}) != 1) return {};
        return get_w(kBuf);
    }
};

class VolumeNamesTest : public ::testing::TestWithParam<int> {
protected:
    bool x64() const { return GetParam() == 64; }
    Drives drives;
};

bool is_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }

// Naming a Volume: "\\?\Volume{GUID}\" with the trailing backslash; the
// example GUIDs are lower-case. RFC 4122 4.1.3 / 4.1.1: a name-based SHA-1
// UUID has version 5 and the 10x variant.
TEST_P(VolumeNamesTest, GuidPathHasTheDocumentedForm) {
    Harness hn(x64(), drives);
    for (const char* drive : {"C:\\", "D:\\"}) {
        const std::string name = hn.volume_name(drive);
        ASSERT_EQ(name.size(), kGuidPathChars) << drive;
        EXPECT_EQ(name.substr(0, 11), "\\\\?\\Volume{");
        EXPECT_EQ(name.substr(47), "}\\");
        const std::string guid = name.substr(11, 36);
        for (usize i = 0; i < guid.size(); ++i) {
            const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
            EXPECT_TRUE(dash ? guid[i] == '-' : is_hex(guid[i])) << guid;
        }
        EXPECT_EQ(guid[14], '5') << guid;
        EXPECT_NE(std::string("89ab").find(guid[19]), std::string::npos) << guid;
    }
}

TEST_P(VolumeNamesTest, GuidIsStableAcrossCallsAndManagersAndDistinctPerDrive) {
    Harness first(x64(), drives);
    const std::string c = first.volume_name("C:\\");
    const std::string d = first.volume_name("D:\\");
    ASSERT_FALSE(c.empty());
    EXPECT_EQ(first.volume_name("c:\\"), c);
    EXPECT_NE(c, d);
    Harness second(x64(), drives);
    EXPECT_EQ(second.volume_name("C:\\"), c);
    EXPECT_EQ(second.volume_name("D:\\"), d);
    // A volume GUID path is itself a mount point of its volume.
    EXPECT_EQ(second.volume_name(c), c);
}

// last_error_on_success_probe: GetVolumeNameForVolumeMountPointW ok err=0xea.
TEST_P(VolumeNamesTest, MountPointSuccessLeavesMoreData) {
    Harness hn(x64(), drives);
    hn.put_w(kStr, "C:\\");
    hn.pre();
    EXPECT_EQ(hn.call("GetVolumeNameForVolumeMountPointW", {kStr, kBuf, 50}), 1u);
    EXPECT_EQ(hn.le(), error_codes::ERROR_MORE_DATA);
}

TEST_P(VolumeNamesTest, MountPointAnsiMatchesWide) {
    Harness hn(x64(), drives);
    const std::string c = hn.volume_name("C:\\");
    hn.put_a(kStr, "C:\\");
    EXPECT_EQ(hn.call("GetVolumeNameForVolumeMountPointA", {kStr, kBuf2, 50}), 1u);
    EXPECT_EQ(hn.get_a(kBuf2), c);
}

// Learn (GetVolumePathNamesForVolumeName): a multi-string with an extra NUL;
// lpcchReturnLength is the WCHARs copied.
TEST_P(VolumeNamesTest, PathNamesRoundTripTheDriveLetter) {
    Harness hn(x64(), drives);
    for (const char* drive : {"C:\\", "D:\\"}) {
        const std::string name = hn.volume_name(drive);
        hn.put_w(kStr, name);
        hn.fill(kBuf, 64);
        hn.pre();
        EXPECT_EQ(hn.call("GetVolumePathNamesForVolumeNameW", {kStr, kBuf, 64, kCell}), 1u) << drive;
        EXPECT_EQ(hn.le(), error_codes::ERROR_MORE_DATA) << drive;
        EXPECT_EQ(hn.memory.read_u32(kCell).value(), 5u) << drive;
        EXPECT_EQ(hn.get_w(kBuf), drive);
        EXPECT_EQ(hn.memory.read_u16(kBuf + 8).value(), 0u);

        hn.put_a(kStr, name);
        EXPECT_EQ(hn.call("GetVolumePathNamesForVolumeNameA", {kStr, kBuf2, 64, kCell}), 1u) << drive;
        EXPECT_EQ(hn.get_a(kBuf2), drive);
        EXPECT_EQ(hn.memory.read_u8(kBuf2 + 4).value(), 0u);
    }
}

// Naming a Volume: input GUID paths need the trailing backslash. The errors
// need oracle rows.
TEST_P(VolumeNamesTest, PathNamesRejectsUnknownAndUnterminatedNames) {
    Harness hn(x64(), drives);
    std::string name = hn.volume_name("C:\\");
    name.pop_back();
    hn.put_w(kStr, name);
    hn.pre();
    EXPECT_EQ(hn.call("GetVolumePathNamesForVolumeNameW", {kStr, kBuf, 64, kCell}), 0u);
    EXPECT_EQ(hn.le(), error_codes::ERROR_INVALID_NAME);
    hn.put_w(kStr, "\\\\?\\Volume{01234567-89ab-cdef-0123-456789abcdef}\\");
    hn.pre();
    EXPECT_EQ(hn.call("GetVolumePathNamesForVolumeNameW", {kStr, kBuf, 64, kCell}), 0u);
    EXPECT_EQ(hn.le(), error_codes::ERROR_FILE_NOT_FOUND);
}

// Learn (FindFirstVolume / FindNextVolume): every volume once, then
// ERROR_NO_MORE_FILES; FindVolumeClose ends the handle.
TEST_P(VolumeNamesTest, FindVolumeEnumeratesEveryDriveOnce) {
    for (bool ansi : {false, true}) {
        Harness hn(x64(), drives);
        const std::set<std::string> expected = {hn.volume_name("C:\\"), hn.volume_name("D:\\")};
        const auto get = [&] { return ansi ? hn.get_a(kBuf2) : hn.get_w(kBuf2); };
        const u64 search = hn.call(ansi ? "FindFirstVolumeA" : "FindFirstVolumeW", {kBuf2, 64});
        ASSERT_NE(search, hn.invalid_handle());
        std::multiset<std::string> seen = {get()};
        while (hn.call(ansi ? "FindNextVolumeA" : "FindNextVolumeW", {search, kBuf2, 64}) == 1) {
            seen.insert(get());
            ASSERT_LE(seen.size(), 2u);
        }
        EXPECT_EQ(hn.le(), error_codes::ERROR_NO_MORE_FILES);
        EXPECT_EQ(std::set<std::string>(seen.begin(), seen.end()), expected);
        EXPECT_EQ(seen.size(), expected.size());
        EXPECT_EQ(hn.call("FindVolumeClose", {search}), 1u);
        hn.pre();
        EXPECT_EQ(hn.call("FindVolumeClose", {search}), 0u);
        EXPECT_EQ(hn.le(), error_codes::ERROR_INVALID_HANDLE);
        EXPECT_EQ(hn.call("FindNextVolumeW", {search, kBuf2, 64}), 0u);
        EXPECT_EQ(hn.le(), error_codes::ERROR_INVALID_HANDLE);
    }
}

// The short-buffer error is the one the owner gave; needs an oracle row.
TEST_P(VolumeNamesTest, FindVolumeShortBufferFails) {
    Harness hn(x64(), drives);
    hn.pre();
    EXPECT_EQ(hn.call("FindFirstVolumeW", {kBuf, 49}), hn.invalid_handle());
    EXPECT_EQ(hn.le(), error_codes::ERROR_FILENAME_EXCED_RANGE);
    const u64 search = hn.call("FindFirstVolumeW", {kBuf, 50});
    ASSERT_NE(search, hn.invalid_handle());
    EXPECT_EQ(hn.call("FindNextVolumeW", {search, kBuf, 49}), 0u);
    EXPECT_EQ(hn.le(), error_codes::ERROR_FILENAME_EXCED_RANGE);
    EXPECT_EQ(hn.call("FindNextVolumeW", {search, kBuf, 50}), 1u);
    EXPECT_EQ(hn.get_w(kBuf), hn.volume_name("D:\\"));
    EXPECT_EQ(hn.call("FindVolumeClose", {search}), 1u);
}

struct VolumeInfoOut {
    u64 ret;
    u32 err;
    u32 serial;
    u32 max_component;
    u32 flags;
    std::string fs;
};

VolumeInfoOut volume_info(Harness& hn, bool ansi, const std::string& root) {
    ansi ? hn.put_a(kStr, root) : hn.put_w(kStr, root);
    for (GuestAddr cell = kCell; cell < kCell + 12; cell += 4) (void)hn.memory.write_u32(cell, 0);
    hn.fill(kBuf2, 64);
    hn.pre();
    VolumeInfoOut out{};
    out.ret = hn.call(ansi ? "GetVolumeInformationA" : "GetVolumeInformationW",
                      {kStr, kBuf, 64, kCell, kCell + 4, kCell + 8, kBuf2, 32});
    out.err = hn.le();
    out.serial = hn.memory.read_u32(kCell).value();
    out.max_component = hn.memory.read_u32(kCell + 4).value();
    out.flags = hn.memory.read_u32(kCell + 8).value();
    out.fs = ansi ? hn.get_a(kBuf2) : hn.get_w(kBuf2, 32);
    return out;
}

// Naming a Volume: functions that take a volume GUID path need the trailing
// backslash, and the GUID root is the volume's root directory.
TEST_P(VolumeNamesTest, VolumeInformationOnTheGuidRootMatchesTheDriveRoot) {
    Harness hn(x64(), drives);
    const std::string guid = hn.volume_name("C:\\");
    for (bool ansi : {false, true}) {
        const VolumeInfoOut by_letter = volume_info(hn, ansi, "C:\\");
        const VolumeInfoOut by_guid = volume_info(hn, ansi, guid);
        ASSERT_EQ(by_letter.ret, 1u) << ansi;
        EXPECT_EQ(by_letter.err, kPre) << ansi;
        EXPECT_EQ(by_guid.ret, 1u) << ansi;
        EXPECT_EQ(by_guid.err, kPre) << ansi;
        EXPECT_EQ(by_guid.serial, by_letter.serial) << ansi;
        EXPECT_EQ(by_guid.max_component, by_letter.max_component) << ansi;
        EXPECT_EQ(by_guid.flags, by_letter.flags) << ansi;
        EXPECT_EQ(by_guid.fs, by_letter.fs) << ansi;
    }
}

// files_ns_probe GetVolumeInformationW_noslash (123), _subdir (144), _Q (3),
// for the GUID spelling of each.
TEST_P(VolumeNamesTest, VolumeInformationRejectsBadGuidRoots) {
    Harness hn(x64(), drives);
    std::string guid = hn.volume_name("C:\\");
    const std::pair<std::string, u32> rows[] = {
        {guid.substr(0, guid.size() - 1), error_codes::ERROR_INVALID_NAME},
        {guid + "dir\\", error_codes::ERROR_DIR_NOT_ROOT},
        {"\\\\?\\Volume{01234567-89ab-cdef-0123-456789abcdef}\\", error_codes::ERROR_PATH_NOT_FOUND},
        {"C:", error_codes::ERROR_INVALID_NAME},
        {"Q:\\", error_codes::ERROR_PATH_NOT_FOUND},
    };
    for (bool ansi : {false, true}) {
        for (const auto& [root, error] : rows) {
            const VolumeInfoOut out = volume_info(hn, ansi, root);
            EXPECT_EQ(out.ret, 0u) << root << ansi;
            EXPECT_EQ(out.err, error) << root << ansi;
        }
    }
}

// Learn (GetVolumePathName): the root of the volume the path is on, keeping
// the "\\?\" form; the boot volume without a volume qualifier; an empty
// string fails with ERROR_SUCCESS; a buffer one short drops the backslash.
// last_error_on_success_probe: success leaves ERROR_MORE_DATA.
TEST_P(VolumeNamesTest, VolumePathNameReturnsTheMountPoint) {
    Harness hn(x64(), drives);
    const std::string guid = hn.volume_name("D:\\");
    const std::pair<std::string, std::string> rows[] = {
        {"D:\\some\\file.txt", "D:\\"},
        {"\\\\?\\D:\\Windows", "\\\\?\\D:\\"},
        {"\\\\.\\D:\\Windows", "\\\\.\\D:\\"},
        {"relative\\name", "C:\\"},
        {guid + "dir\\file", guid},
    };
    for (const auto& [path, root] : rows) {
        hn.put_w(kStr, path);
        hn.pre();
        EXPECT_EQ(hn.call("GetVolumePathNameW", {kStr, kBuf, 64}), 1u) << path;
        EXPECT_EQ(hn.le(), error_codes::ERROR_MORE_DATA) << path;
        EXPECT_EQ(hn.get_w(kBuf), root) << path;
    }
    hn.put_w(kStr, "");
    hn.pre();
    EXPECT_EQ(hn.call("GetVolumePathNameW", {kStr, kBuf, 64}), 0u);
    EXPECT_EQ(hn.le(), error_codes::ERROR_SUCCESS);

    hn.put_w(kStr, "C:");
    EXPECT_EQ(hn.call("GetVolumePathNameW", {kStr, kBuf, 4}), 1u);
    EXPECT_EQ(hn.get_w(kBuf), "C:\\");
    EXPECT_EQ(hn.call("GetVolumePathNameW", {kStr, kBuf, 3}), 1u);
    EXPECT_EQ(hn.get_w(kBuf), "C:");
    EXPECT_EQ(hn.call("GetVolumePathNameW", {kStr, kBuf, 2}), 0u);

    hn.put_a(kStr, "D:\\x");
    EXPECT_EQ(hn.call("GetVolumePathNameA", {kStr, kBuf2, 64}), 1u);
    EXPECT_EQ(hn.get_a(kBuf2), "D:\\");
}

// Naming a Volume: CreateFile treats "\\?\Volume{GUID}\" as the volume's
// root directory, so a path beneath it is the file on that drive.
TEST_P(VolumeNamesTest, CreateFileOpensAPathUnderTheGuidRoot) {
    Harness hn(x64(), drives);
    hn.put_w(kStr, hn.volume_name("C:\\") + "file.txt");
    const u64 h = hn.call("CreateFileW", {kStr, kGenericRead, 7, 0, kOpenExisting, 0, 0});
    EXPECT_NE(h, hn.invalid_handle());
    hn.put_w(kStr, hn.volume_name("D:\\") + "file.txt");
    hn.pre();
    EXPECT_EQ(hn.call("CreateFileW", {kStr, kGenericRead, 7, 0, kOpenExisting, 0, 0}), hn.invalid_handle());
    EXPECT_EQ(hn.le(), error_codes::ERROR_FILE_NOT_FOUND);
}

std::string volume_oracle_row(std::string_view name) {
    std::ifstream expected(std::string(VITREO_SOURCE_DIR) +
                           "/tests/oracle_data/volume_guid_probe.expected");
    const std::string prefix = std::string(name) + " ";
    for (std::string line; std::getline(expected, line);) {
        if (line.starts_with(prefix)) return line.substr(prefix.size());
    }
    ADD_FAILURE() << "Missing volume GUID oracle row " << name;
    return {};
}

constexpr char kUnknownVolume[] = "\\\\?\\Volume{01234567-89ab-cdef-0123-456789abcdef}\\";

TEST_P(VolumeNamesTest, MountPointFailuresMatchWindows) {
    Harness hn(x64(), drives);
    struct Case { const char* row; const char* path; u32 capacity; };
    const Case cases[] = {
        {"mount_empty", "", 128},
        {"mount_drive_no_slash", "C:", 128},
        {"mount_subdir", "C:\\dir", 128},
        {"mount_subdir_slash", "C:\\dir\\", 128},
        {"mount_unmounted_drive", "Q:\\", 128},
        {"mount_bad_drive", "?:\\", 128},
        {"mount_unknown_guid", kUnknownVolume, 128},
        {"mount_short", "C:\\", 3},
        {"mount_zero", "C:\\", 0},
    };
    for (const auto& [name, path, capacity] : cases) {
        SCOPED_TRACE(name);
        const std::string row = volume_oracle_row(name);
        unsigned w_ok, w_error, w_first, a_ok, a_error, a_first;
        ASSERT_EQ(std::sscanf(row.c_str(), "W ok=%u err=%u first=%x A ok=%u err=%u first=%x",
                              &w_ok, &w_error, &w_first, &a_ok, &a_error, &a_first), 6);
        hn.put_w(kStr, path);
        ASSERT_TRUE(hn.memory.write_u16(kBuf, 0x2323));
        hn.pre();
        EXPECT_EQ(hn.call("GetVolumeNameForVolumeMountPointW", {kStr, kBuf, capacity}), w_ok);
        EXPECT_EQ(hn.le(), w_error);
        EXPECT_EQ(hn.memory.read_u16(kBuf).value(), w_first);

        hn.put_a(kStr, path);
        ASSERT_TRUE(hn.memory.write_u8(kBuf, 0x23));
        hn.pre();
        EXPECT_EQ(hn.call("GetVolumeNameForVolumeMountPointA", {kStr, kBuf, capacity}), a_ok);
        EXPECT_EQ(hn.le(), a_error);
        EXPECT_EQ(hn.memory.read_u8(kBuf).value(), a_first);
    }
}

TEST_P(VolumeNamesTest, PathNamesBufferBoundariesMatchWindows) {
    Harness hn(x64(), drives);
    const std::string guid = hn.volume_name("C:\\");
    for (u32 capacity : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 64u}) {
        SCOPED_TRACE(capacity);
        const auto row = volume_oracle_row("paths_" + std::to_string(capacity));
        unsigned w_ok, w_error, w_length, a_ok, a_error, a_length;
        std::array<unsigned, 5> w_out{}, a_out{};
        ASSERT_EQ(std::sscanf(
            row.c_str(), "W ok=%u err=%u need=%u out=%x,%x,%x,%x,%x A ok=%u err=%u need=%u out=%x,%x,%x,%x,%x",
            &w_ok, &w_error, &w_length, &w_out[0], &w_out[1], &w_out[2], &w_out[3], &w_out[4],
            &a_ok, &a_error, &a_length, &a_out[0], &a_out[1], &a_out[2], &a_out[3], &a_out[4]), 16);
        hn.put_w(kStr, guid);
        hn.put_a(kBuf2, guid);
        for (bool wide : {true, false}) {
            for (usize i = 0; i < 10; ++i) ASSERT_TRUE(hn.memory.write_u8(kBuf + i, 0x23));
            hn.pre();
            const auto api = wide ? "GetVolumePathNamesForVolumeNameW" : "GetVolumePathNamesForVolumeNameA";
            EXPECT_EQ(hn.call(api, {wide ? kStr : kBuf2, kBuf, capacity, kCell}), wide ? w_ok : a_ok);
            EXPECT_EQ(hn.le(), wide ? w_error : a_error);
            EXPECT_EQ(hn.memory.read_u32(kCell).value(), wide ? w_length : a_length);
            for (usize i = 0; i < w_out.size(); ++i) {
                if (wide) EXPECT_EQ(hn.memory.read_u16(kBuf + 2 * i).value(), w_out[i]) << i;
                else EXPECT_EQ(hn.memory.read_u8(kBuf + i).value(), a_out[i]) << i;
            }
        }
    }
}

TEST_P(VolumeNamesTest, FindNextVolumeRetriesTheSameEntryAfterShortBuffer) {
    Harness hn(x64(), drives);
    const auto row = volume_oracle_row("next_short");
    unsigned w_ok, w_error, w_first, w_retry, w_same, a_ok, a_error, a_first, a_retry, a_same;
    ASSERT_EQ(std::sscanf(
        row.c_str(), "W ok=%u err=%u first=%x retry=%u same_second=%u A ok=%u err=%u first=%x retry=%u same_second=%u",
        &w_ok, &w_error, &w_first, &w_retry, &w_same, &a_ok, &a_error, &a_first, &a_retry, &a_same), 10);
    const auto expected_second = hn.volume_name("D:\\");
    for (bool wide : {true, false}) {
        const auto first = wide ? "FindFirstVolumeW" : "FindFirstVolumeA";
        const auto next = wide ? "FindNextVolumeW" : "FindNextVolumeA";
        const auto handle = hn.call(first, {kBuf, 64});
        ASSERT_NE(handle, hn.invalid_handle());
        ASSERT_TRUE(hn.memory.write_u16(kBuf, 0x2323));
        hn.pre();
        EXPECT_EQ(hn.call(next, {handle, kBuf, 3}), wide ? w_ok : a_ok);
        EXPECT_EQ(hn.le(), wide ? w_error : a_error);
        if (wide) EXPECT_EQ(hn.memory.read_u16(kBuf).value(), w_first);
        else EXPECT_EQ(hn.memory.read_u8(kBuf).value(), a_first);
        EXPECT_EQ(hn.call(next, {handle, kBuf, 64}), wide ? w_retry : a_retry);
        EXPECT_EQ((wide ? hn.get_w(kBuf) : hn.get_a(kBuf)) == expected_second,
                  (wide ? w_same : a_same) != 0);
        EXPECT_EQ(hn.call("FindVolumeClose", {handle}), 1u);
    }
}

TEST_P(VolumeNamesTest, CreateFileRejectsUnknownGuidLikeWindows) {
    Harness hn(x64(), drives);
    const std::string root = kUnknownVolume;
    const std::pair<const char*, std::string> rows[] = {
        {"open_unknown_root", root},
        {"open_unknown_child", root + "file.txt"},
        {"open_unknown_device", root.substr(0, root.size() - 1)},
    };
    for (const auto& [name, path] : rows) {
        const auto row = volume_oracle_row(name);
        unsigned w_ok, w_error, a_ok, a_error;
        ASSERT_EQ(std::sscanf(row.c_str(), "W ok=%u err=%u A ok=%u err=%u",
                              &w_ok, &w_error, &a_ok, &a_error), 4);
        for (bool wide : {true, false}) {
            if (wide) hn.put_w(kStr, path);
            else hn.put_a(kStr, path);
            hn.pre();
            const auto api = wide ? "CreateFileW" : "CreateFileA";
            EXPECT_EQ(hn.call(api, {kStr, 0, 0, 0, kOpenExisting, 0x02000000, 0}) !=
                          hn.invalid_handle(), (wide ? w_ok : a_ok) != 0);
            EXPECT_EQ(hn.le(), wide ? w_error : a_error);
        }
    }
}

TEST_P(VolumeNamesTest, FileApisResolveGuidPathsOnTheNamedDrive) {
    Harness hn(x64(), drives);
    const auto root = hn.volume_name("D:\\");
    for (bool wide : {true, false}) {
        const std::string leaf = wide ? "wide.txt" : "ansi.txt";
        std::ofstream(drives.d + "/" + leaf) << "D";
        const auto put = [&](GuestAddr addr, const std::string& path) {
            if (wide) hn.put_w(addr, path);
            else hn.put_a(addr, path);
        };
        put(kStr, root + leaf);
        EXPECT_NE(hn.call(wide ? "GetFileAttributesW" : "GetFileAttributesA", {kStr}), 0xFFFFFFFFu);
        EXPECT_EQ(hn.call(wide ? "GetFileAttributesExW" : "GetFileAttributesExA",
                          {kStr, 0, kBuf}), 1u);
        const auto opened = hn.call(wide ? "CreateFileW" : "CreateFileA",
                                    {kStr, kGenericRead, 7, 0, kOpenExisting, 0, 0});
        ASSERT_NE(opened, hn.invalid_handle());
        EXPECT_EQ(hn.call("ReadFile", {opened, kBuf, 1, kCell, 0}), 1u);
        EXPECT_EQ(hn.memory.read_u8(kBuf).value(), 'D');
        EXPECT_TRUE(hn.files->close_file(static_cast<Handle>(opened)));
        auto found = hn.call(wide ? "FindFirstFileW" : "FindFirstFileA", {kStr, kBuf});
        ASSERT_NE(found, hn.invalid_handle());
        EXPECT_EQ(hn.call("FindClose", {found}), 1u);
        found = hn.call(wide ? "FindFirstFileExW" : "FindFirstFileExA", {kStr, 0, kBuf, 0, 0, 0});
        ASSERT_NE(found, hn.invalid_handle());
        EXPECT_EQ(hn.call("FindClose", {found}), 1u);
        put(kBuf2, root + (wide ? "wide-dir" : "ansi-dir"));
        EXPECT_EQ(hn.call(wide ? "CreateDirectoryW" : "CreateDirectoryA", {kBuf2, 0}), 1u);
        const std::string moved = std::string(wide ? "wide-dir\\" : "ansi-dir\\") + leaf;
        put(kBuf2, "D:\\" + moved);
        EXPECT_EQ(hn.call(wide ? "MoveFileW" : "MoveFileA", {kStr, kBuf2}), 1u);
        put(kStr, root + moved);
        EXPECT_EQ(hn.call(wide ? "DeleteFileW" : "DeleteFileA", {kStr}), 1u);
    }
}

TEST_P(VolumeNamesTest, GetDriveTypeOnVolumeGuidPathsMatchesWindows) {
    Harness hn(x64(), drives);
    const std::string root = hn.volume_name("C:\\");
    const std::pair<const char*, std::string> cases[] = {
        {"type_guid_root", root},
        {"type_guid_subdir", root + "dir\\"},
        {"type_guid_no_slash", root.substr(0, root.size() - 1)},
        {"type_unknown_guid", kUnknownVolume},
    };
    for (const auto& [name, path] : cases) {
        const auto row = volume_oracle_row(name);
        unsigned w_type, w_error, a_type, a_error;
        ASSERT_EQ(std::sscanf(row.c_str(), "W type=%u err=%u A type=%u err=%u",
                              &w_type, &w_error, &a_type, &a_error), 4);
        hn.put_w(kStr, path);
        hn.pre();
        EXPECT_EQ(hn.call("GetDriveTypeW", {kStr}), w_type);
        EXPECT_EQ(hn.le(), w_error);
        hn.put_a(kStr, path);
        hn.pre();
        EXPECT_EQ(hn.call("GetDriveTypeA", {kStr}), a_type);
        EXPECT_EQ(hn.le(), a_error);
    }
}

TEST_P(VolumeNamesTest, NativeFileApisOpenTheVolumeGuidPath) {
    Harness hn(x64(), drives);
    std::ofstream(drives.d + "/nt.txt") << "D";
    const std::string native = "\\??\\" + hn.volume_name("D:\\").substr(4) + "nt.txt";
    constexpr GuestAddr name = kBuf, oa = kBuf + 32, iosb = kBuf + 96, handle = kCell;
    hn.put_w(kStr, native);
    const std::array<Byte, 112> zero{};
    ASSERT_TRUE(hn.memory.write_bytes(kBuf, zero.data(), zero.size()));
    const u16 length = static_cast<u16>(native.size() * 2);
    ASSERT_TRUE(hn.memory.write_u16(name, length));
    ASSERT_TRUE(hn.memory.write_u16(name + 2, length + 2));
    ASSERT_TRUE(hn.m.write_ptr(name + (x64() ? 8 : 4), kStr));
    ASSERT_TRUE(hn.memory.write_u32(oa, x64() ? 48 : 24));
    ASSERT_TRUE(hn.m.write_ptr(oa + (x64() ? 16 : 8), name));
    ASSERT_TRUE(hn.memory.write_u32(oa + (x64() ? 24 : 12), 0x40));  // OBJ_CASE_INSENSITIVE
    ASSERT_EQ(hn.call("NtOpenFile", {handle, 1, oa, iosb, 7, 0}), 0u);
    const auto first = hn.m.read_ptr(handle);
    ASSERT_TRUE(first);
    EXPECT_NE(first.value(), 0u);
    EXPECT_EQ(hn.call("NtClose", {first.value()}), 0u);
    ASSERT_EQ(hn.call("NtCreateFile", {handle, 1, oa, iosb, 0, 0, 7, 1, 0, 0, 0}), 0u);
    const auto second = hn.m.read_ptr(handle);
    ASSERT_TRUE(second);
    EXPECT_NE(second.value(), 0u);
    EXPECT_EQ(hn.call("NtClose", {second.value()}), 0u);
}

INSTANTIATE_TEST_SUITE_P(Abi, VolumeNamesTest, ::testing::Values(32, 64),
                         [](const auto& info) { return "x" + std::to_string(info.param == 32 ? 86 : 64); });

}  // namespace
