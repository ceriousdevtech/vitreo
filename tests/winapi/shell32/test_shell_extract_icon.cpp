// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_shell_extract_icon.cpp
/// @brief ExtractIconW / ExtractIconExW / ExtractIconExA and
///        SHGetFolderLocation.
///
/// Expected values are lines of tests/oracle_data/wine_staples_lib_probe
/// {32,64}.expected (x86 = x64). The .ico fixture is
/// tools/oracle_probe/wine_staples_icons/one.ico (a 16x16 and a 32x32 image).

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "winapi/system/shell32/shell_paths.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/heap/heap.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "winapi/user32/resources/icon_planes.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/host_filesystem.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

namespace fs = std::filesystem;

class ShellExtractIconTest : public ::testing::Test {
protected:
    static constexpr GuestAddr kData = 0x30000, kStack = 0x38000;

    void SetUp() override {
        root = fs::temp_directory_path() / ("vitreo-extracticon-" + std::to_string(::getpid()));
        fs::remove_all(root);
        fs::create_directories(root);
        const fs::path fixture = fs::path(VITREO_SOURCE_DIR) / "tests/winapi/shell32/fixtures/one.ico";
        fs::copy_file(fixture, root / "one.ico");
        std::ofstream(root / "plain.txt") << "just text\r\n";
        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root.string())).is_ok());
        ASSERT_TRUE(memory.map_region(kData, 0x10000, MemoryProtection::ReadWrite).is_ok());
        mgr.set_icon_sources(nullptr, &resources);
        exports = create_shell_path_thunks(mgr);
    }
    void TearDown() override { fs::remove_all(root); }

    u64 call(const char* name, std::vector<u64> args, bool is64) {
        cpu = cpu::CpuState{};
        if (is64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = kStack;
        for (usize i = 0; i < args.size(); ++i) {
            if (is64) {
                if (i == 0) cpu.gpr.rcx = args[i];
                else if (i == 1) cpu.gpr.rdx = args[i];
                else if (i == 2) cpu.gpr.r8 = args[i];
                else if (i == 3) cpu.gpr.r9 = args[i];
                else (void)memory.write_u64(kStack + 0x28 + (i - 4) * 8, args[i]);
            } else {
                (void)memory.write_u32(kStack + 4 + i * 4, static_cast<u32>(args[i]));
            }
        }
        Marshaler m(memory);
        m.attach_cpu(cpu);
        for (const auto& e : exports.entries) {
            if (e.name == name) {
                e.handler(m);
                return is64 ? cpu.gpr.rax : static_cast<u32>(cpu.gpr.rax);
            }
        }
        ADD_FAILURE() << name;
        return 0;
    }
    GuestAddr wide(GuestAddr at, std::u16string_view text) {
        for (usize i = 0; i <= text.size(); ++i)
            (void)memory.write_u16(at + static_cast<GuestAddr>(i) * 2, i < text.size() ? text[i] : 0);
        return at;
    }
    u32 icon_width(u64 h) {
        const auto planes = resources.icon_planes(static_cast<u32>(h));
        return planes ? planes->width : 0;
    }

    fs::path root;
    capsule::Vfs vfs;
    windowing::CocoaBridge bridge;
    GuestMemory memory;
    HandleTable handles;
    VirtualMemoryManager vmm{memory};
    HeapManager heap_mgr{vmm, memory, handles};
    ComTaskMemoryManager task_memory{heap_mgr};
    ProcessManager process_mgr;
    ResourceManager resources{memory};
    ShellPathManager mgr{vfs, bridge, memory, process_mgr, task_memory};
    DllExports exports;
    cpu::CpuState cpu;
};

TEST_F(ShellExtractIconTest, ExtractIconWReadsIcoFilesAndFailsLikeWindows) {
    for (const bool is64 : {false, true}) {
        SCOPED_TRACE(is64 ? "x64" : "x86");
        const GuestAddr ico = wide(kData, u"C:\\one.ico");
        // ico_count 1; ico_0 a 32x32 icon; ico_1 NULL; ico_id3 the icon
        set_last_error(0xDEAD);
        EXPECT_EQ(call("ExtractIconW", {0x400000, ico, 0xFFFFFFFFu}, is64), 1u);
        EXPECT_EQ(get_last_error(), 0u);
        const u64 h = call("ExtractIconW", {0x400000, ico, 0}, is64);
        ASSERT_GT(h, 1u);
        EXPECT_EQ(icon_width(h), 32u);
        EXPECT_EQ(call("ExtractIconW", {0x400000, ico, 1}, is64), 0u);
        EXPECT_GT(call("ExtractIconW", {0x400000, ico, static_cast<u32>(-3)}, is64), 1u);
        // text_0 / text_count: NULL, last error 0
        set_last_error(0xDEAD);
        EXPECT_EQ(call("ExtractIconW", {0, wide(kData, u"C:\\plain.txt"), 0}, is64), 0u);
        EXPECT_EQ(get_last_error(), 0u);
        // missing_0: NULL / ERROR_FILE_NOT_FOUND; empty_path / null_path: 87
        EXPECT_EQ(call("ExtractIconW", {0, wide(kData, u"C:\\nosuchfile.dll"), 0}, is64), 0u);
        EXPECT_EQ(get_last_error(), 2u);
        EXPECT_EQ(call("ExtractIconW", {0, wide(kData, u""), 0}, is64), 0u);
        EXPECT_EQ(get_last_error(), 87u);
        EXPECT_EQ(call("ExtractIconW", {0, 0, 0}, is64), 0u);
        EXPECT_EQ(get_last_error(), 87u);
    }
}

TEST_F(ShellExtractIconTest, ExtractIconExFillsLargeAndSmallArrays) {
    const GuestAddr large = kData + 0x800, small = kData + 0x900;
    for (const bool is64 : {false, true}) {
        SCOPED_TRACE(is64 ? "x64" : "x86");
        const u32 ptr = is64 ? 8 : 4;
        const auto fill = [&] {
            for (u32 i = 0; i < 4; ++i) {
                (void)memory.write_u64(large + i * 8, 0x77);
                (void)memory.write_u64(small + i * 8, 0x77);
            }
        };
        const auto slot = [&](GuestAddr a, u32 i) {
            return is64 ? memory.read_u64(a + i * ptr).value() : memory.read_u32(a + i * ptr).value();
        };
        const GuestAddr ico = wide(kData, u"C:\\one.ico");
        // ex_ico_count 1; ex_none (no arrays) is the count too
        EXPECT_EQ(call("ExtractIconExW", {ico, 0xFFFFFFFFu, 0, 0, 0}, is64), 1u);
        EXPECT_EQ(call("ExtractIconExW", {ico, 0, 0, 0, 3}, is64), 1u);
        // ex_n0: nIcons 0 with arrays -> UINT_MAX, nothing touched
        fill();
        set_last_error(0xDEAD);
        EXPECT_EQ(call("ExtractIconExW", {ico, 0, large, small, 0}, is64), 0xFFFFFFFFu);
        EXPECT_EQ(get_last_error(), 0xDEADu);
        EXPECT_EQ(slot(large, 0), 0x77u);
        // ex_ico: 1, L0 32x32, S0 16x16, the slot past the icon NULL
        fill();
        EXPECT_EQ(call("ExtractIconExW", {ico, 0, large, small, 2}, is64), 1u);
        EXPECT_EQ(icon_width(slot(large, 0)), 32u);
        EXPECT_EQ(icon_width(slot(small, 0)), 16u);
        EXPECT_EQ(slot(large, 1), 0u);
        EXPECT_EQ(slot(small, 1), 0u);
        // ex_large_only: the large and the small icon of the group in turn
        fill();
        EXPECT_EQ(call("ExtractIconExW", {ico, 0, large, 0, 2}, is64), 2u);
        EXPECT_EQ(icon_width(slot(large, 0)), 32u);
        EXPECT_EQ(icon_width(slot(large, 1)), 16u);
        // index -1 with arrays: the count, nIcons slots cleared
        fill();
        EXPECT_EQ(call("ExtractIconExW", {ico, 0xFFFFFFFFu, large, small, 2}, is64), 1u);
        EXPECT_EQ(slot(large, 0), 0u);
        EXPECT_EQ(slot(small, 1), 0u);
        // ex_text 0 (slots NULL); ex_missing UINT_MAX / 2; ex_missing_count 0 / 2
        fill();
        EXPECT_EQ(call("ExtractIconExW", {wide(kData, u"C:\\plain.txt"), 0, large, small, 2}, is64), 0u);
        EXPECT_EQ(slot(large, 0), 0u);
        set_last_error(0xDEAD);
        EXPECT_EQ(call("ExtractIconExW", {wide(kData, u"C:\\nosuchfile.dll"), 0, large, small, 2}, is64), 0xFFFFFFFFu);
        EXPECT_EQ(get_last_error(), 2u);
        EXPECT_EQ(call("ExtractIconExW", {wide(kData, u"C:\\nosuchfile.dll"), 0xFFFFFFFFu, 0, 0, 0}, is64), 0u);
        EXPECT_EQ(get_last_error(), 2u);
        // ExtractIconExA reads the ANSI name
        const char name[] = "C:\\one.ico";
        (void)memory.write_bytes(kData + 0x400, reinterpret_cast<const u8*>(name), sizeof(name));
        EXPECT_EQ(call("ExtractIconExA", {kData + 0x400, 0xFFFFFFFFu, 0, 0, 0}, is64), 1u);
    }
}

TEST_F(ShellExtractIconTest, SHGetFolderLocationValidatesLikeWindows) {
    const GuestAddr out = kData + 0x800;
    for (const bool is64 : {false, true}) {
        SCOPED_TRACE(is64 ? "x64" : "x86");
        // null_out / null_out_invalid: E_INVALIDARG
        EXPECT_EQ(call("SHGetFolderLocation", {0, 0x1A, 0, 0, 0}, is64), 0x80070057u);
        EXPECT_EQ(call("SHGetFolderLocation", {0, 0x7F, 0, 0, 0}, is64), 0x80070057u);
        // invalid_7f / invalid_ff / invalid_neg: E_INVALIDARG with *ppidl NULL
        for (const u32 csidl : {0x7Fu, 0xFFu, 0xFFFFFFFFu}) {
            (void)memory.write_u64(out, 0x1111);
            EXPECT_EQ(call("SHGetFolderLocation", {0, csidl, 0, 0, out}, is64), 0x80070057u);
            EXPECT_EQ(is64 ? memory.read_u64(out).value() : memory.read_u32(out).value(), 0u);
        }
        // drives: S_OK with a PIDL
        (void)memory.write_u64(out, 0);
        EXPECT_EQ(call("SHGetFolderLocation", {0, 0x11, 0, 0, out}, is64), 0u);
        EXPECT_NE(is64 ? memory.read_u64(out).value() : memory.read_u32(out).value(), 0u);
    }
}

}  // namespace
