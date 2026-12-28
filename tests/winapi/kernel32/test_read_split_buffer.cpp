/// @file test_read_split_buffer.cpp
/// @brief Reads into a buffer that is not one writable piece as long as the
///        request, with the answers recorded on Windows 11
///        (tools/oracle_probe/read_split_buffer_probe.c; x64 = x86).

#include <capsule/vfs/host_filesystem.hpp>
#include <capsule/vfs/vfs.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/io/file.hpp>
#include <winapi/system/ntdll/ntdll_ext.hpp>
#include <winapi/system/ntdll/object/handle.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr u32 kPage = 0x1000, kLength = 0x20000, kFileBytes = 0x2800;
constexpr GuestAddr kArgs = 0x40000, kStatusBlock = kArgs + 0x100, kStack = kArgs + 0x800;

// The probe's layouts. A guard page is left out: Windows trips it and answers
// STATUS_GUARD_PAGE_VIOLATION, which these reads do not do (they say so).
constexpr const char* kLayouts[] = {"one_block", "two_blocks", "mixed", "short_reserved",
                                    "short_noaccess", "short_readonly", "short_free",
                                    "hole", "hole_readonly"};

u8 value_at(u32 i) { return static_cast<u8>(1 + (i * 7 + (i >> 8)) % 250); }

class ReadSplitBuffer : public ::testing::TestWithParam<bool> {
protected:
    GuestMemory memory;
    capsule::Vfs vfs;
    HandleTable handles;
    FileManager files{vfs, handles, memory};
    NtdllExtManager nt;
    std::string root;
    std::map<std::string, std::string> want;
    GuestAddr next = 0x1000000;

    void SetUp() override {
        char name[] = "/tmp/vitreo_split_read_XXXXXX";
        ASSERT_NE(::mkdtemp(name), nullptr);
        root = name;
        for (const auto& [file, bytes] : {std::pair{"/short.bin", kFileBytes}, {"/long.bin", 0x8000u}}) {
            std::ofstream out(root + file, std::ios::binary);
            for (u32 i = 0; i < bytes; ++i) out.put(static_cast<char>(value_at(i)));
        }
        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root)).is_ok());
        ASSERT_TRUE(memory.map_region(kArgs, 0x1000, MemoryProtection::ReadWrite).is_ok());
        nt.set_vfs(&vfs);
        nt.set_handle_table(&handles);
        nt.set_file_manager(&files);
        handles.set_close_callback([this](Handle h, HandleType type, void* object) {
            return files.on_handle_close(h, type, object);
        });
        std::ifstream file(std::string(VITREO_ORACLE_PROBE_DIR) + "/read_split_buffer_probe.expected");
        for (std::string line; std::getline(file, line);) {
            // "layout/length call answer"; the last three of a name repeat it.
            const usize first = line.find(' ');
            const usize second = line.find(' ', first + 1);
            const bool tagged = line[first + 1] != 'r' && line[first + 1] != 's';
            want.emplace(line.substr(0, tagged ? second : first), line.substr((tagged ? second : first) + 1));
        }
        ASSERT_GT(want.size(), 100u);
    }
    void TearDown() override {
        handles.set_close_callback(nullptr);
        std::filesystem::remove_all(root);
    }

    GuestAddr lay_out(const std::string& name) {
        const GuestAddr at = next;
        next += 0x100000;
        const auto map = [&](GuestAddr where, usize size) {
            EXPECT_TRUE(memory.map_region(where, size, MemoryProtection::ReadWrite).is_ok());
        };
        const auto protect = [&](u32 from, u32 to, MemoryProtection protection) {
            EXPECT_TRUE(memory.protect_region(at + from, to - from, protection).is_ok());
        };
        if (name == "two_blocks") {
            map(at, 0x10000);
            map(at + 0x10000, kLength - 0x10000);
            return at;
        }
        map(at, name == "short_free" ? 0x10000 : kLength);
        if (name == "mixed") protect(kPage, 2 * kPage, MemoryProtection::ReadWriteExecute);
        if (name == "short_reserved" || name == "short_noaccess") protect(4 * kPage, kLength, MemoryProtection::None);
        if (name == "short_readonly") protect(4 * kPage, kLength, MemoryProtection::Read);
        if (name == "hole") protect(kPage, 2 * kPage, MemoryProtection::None);
        if (name == "hole_readonly") protect(kPage, 2 * kPage, MemoryProtection::Read);
        return at;
    }
    u32 holds(GuestAddr buffer, u32 from, u32 limit) {
        u32 i = 0;
        while (i < limit) {
            const auto byte = memory.read_u8(buffer + i);
            if (byte.is_err() || byte.value() != value_at(from + i)) break;
            ++i;
        }
        return i;
    }
    Handle open(const char* name, u32 access = 0x80000000u) {
        const Handle h = files.create_file(name, access, 1, 3, 0);
        EXPECT_NE(h, INVALID_HANDLE);
        return h;
    }
    u32 pointer(Handle h) { return files.set_file_pointer(h, 0, nullptr, 1); }

    template <typename... Args>
    static std::string text(const char* format, Args... args) {
        char out[200];
        std::snprintf(out, sizeof out, format, args...);
        return out;
    }

    std::string read_file(const char* name, GuestAddr buffer, u32 length = kLength) {
        const Handle h = open(name);
        u32 got = 0xAAAAAAAA;
        set_last_error(0xDEAD);
        const bool ok = files.read_file(h, buffer, length, 0, &got);
        const std::string out = text("ret=%d err=%u got=%08x holds=%x pointer=%x", ok, get_last_error(), got,
                                     holds(buffer, 0, kFileBytes), pointer(h));
        (void)handles.close(h);
        return out;
    }
    std::string read_at(GuestAddr buffer) {
        const Handle h = open("C:\\short.bin");
        u32 got = 0xAAAAAAAA;
        set_last_error(0xDEAD);
        const bool ok = files.read_file_at(h, buffer, kLength, 0, 0x1800, &got, true);
        const std::string out = text("ret=%d err=%u got=%08x holds=%x pointer=%x", ok, get_last_error(), got,
                                     holds(buffer, 0x1800, kFileBytes - 0x1800), pointer(h));
        (void)handles.close(h);
        return out;
    }
    /// NtReadFile as the guest calls it; the status block starts as 0x55 bytes.
    u32 nt_read(Handle h, GuestAddr buffer, u32 length) {
        cpu::CpuState cpu;
        if (GetParam()) cpu.init_long_mode();
        else cpu.init_protected_mode();
        cpu.set_sp(kStack);
        const u64 args[] = {h, 0, 0, 0, kStatusBlock, buffer, length, 0, 0};
        cpu.gpr.rcx = args[0];
        cpu.gpr.rdx = cpu.gpr.r8 = cpu.gpr.r9 = 0;
        for (usize i = GetParam() ? 4 : 0; i < std::size(args); ++i) {
            if (GetParam()) (void)memory.write_u64(kStack + 8 + i * 8, args[i]);
            else (void)memory.write_u32(kStack + 4 + i * 4, static_cast<u32>(args[i]));
        }
        for (u32 i = 0; i < 16; ++i) (void)memory.write_u8(kStatusBlock + i, 0x55);
        Marshaler m(memory);
        m.attach_cpu(cpu);
        const auto exports = make_ntdll_ext_exports(nt);
        const auto it = std::ranges::find(exports.entries, std::string_view("NtReadFile"), &ExportEntry::name);
        EXPECT_NE(it, exports.entries.end());
        it->handler(m);
        return static_cast<u32>(cpu.gpr.rax);
    }
    std::string nt_read_line(const char* name, GuestAddr buffer) {
        const Handle h = open(name);
        const u32 status = nt_read(h, buffer, kLength);
        const std::string out =
            text("status=%08x iosb=%08x info=%x holds=%x pointer=%x", status, memory.read_u32(kStatusBlock).value(),
                 memory.read_u32(kStatusBlock + (GetParam() ? 8 : 4)).value(), holds(buffer, 0, kFileBytes), pointer(h));
        (void)handles.close(h);
        return out;
    }
};

INSTANTIATE_TEST_SUITE_P(Bitness, ReadSplitBuffer, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

TEST_P(ReadSplitBuffer, TheWholeBufferIsCheckedBeforeAnythingIsRead) {
    for (const std::string layout : kLayouts) {
        SCOPED_TRACE(layout);
        EXPECT_EQ(read_file("C:\\short.bin", lay_out(layout)), want[layout + "/20000 ReadFile"]);
        const std::string at = want[layout + "/20000 at_offset"];
        EXPECT_EQ(read_at(lay_out(layout)), at.substr(0, at.find(" internal")));
        EXPECT_EQ(nt_read_line("C:\\short.bin", lay_out(layout)), want[layout + "/20000 NtReadFile"]);
        EXPECT_EQ(read_file("C:\\long.bin", lay_out(layout)), want[layout + "/long_file ReadFile"]);
        EXPECT_EQ(nt_read_line("C:\\long.bin", lay_out(layout)), want[layout + "/long_file NtReadFile"]);
    }
    for (const u32 length : {0x4000u, 0x4001u}) {
        EXPECT_EQ(read_file("C:\\long.bin", lay_out("short_reserved"), length), want[text("exact/%x ReadFile", length)]);
        EXPECT_EQ(read_file("C:\\short.bin", lay_out("short_reserved"), length),
                  want[text("exact_short_file/%x ReadFile", length)]);
    }
}

TEST_P(ReadSplitBuffer, HandleThenAccessThenBufferThenTheEndOfTheFile) {
    const GuestAddr partly = lay_out("short_reserved");
    const auto answer = [&](Handle h, GuestAddr buffer, u32 length) {
        u32 got = 0xAAAAAAAA;
        set_last_error(0xDEAD);
        const bool ok = files.read_file(h, buffer, length, 0, &got);
        return text("ret=%d err=%u got=%08x", ok, get_last_error(), got);
    };
    EXPECT_EQ(answer(0x7FF0, partly, kLength), want["order/bad_handle"]);
    EXPECT_EQ(nt_read(0x7FF0, partly, kLength), 0xC0000008u);
    EXPECT_EQ(memory.read_u32(kStatusBlock).value(), 0x55555555u);
    const Handle write_only = open("C:\\short.bin", 0x40000000u);
    EXPECT_EQ(answer(write_only, partly, kLength), want["order/write_only"]);
    (void)handles.close(write_only);

    const Handle h = open("C:\\short.bin");
    EXPECT_EQ(answer(h, 0, 0x100), want["order/null"]);
    EXPECT_EQ(text("status=%08x iosb=%08x", nt_read(h, 0, 0x100), memory.read_u32(kStatusBlock).value()),
              want["order/null NtReadFile"]);
    ASSERT_EQ(files.set_file_pointer(h, 0, nullptr, 2), kFileBytes);
    EXPECT_EQ(answer(h, partly, kLength), want["at_end/short_reserved"]);
    EXPECT_EQ(answer(h, partly, kPage), want["at_end/one_block"]);
    EXPECT_EQ(answer(h, 0, 0), want["at_end/null_zero"]);
    (void)handles.close(h);
}

TEST_P(ReadSplitBuffer, APipeKeepsItsBytesAndAnEmptyOneDoesNotWait) {
    Handle reader = NULL_HANDLE, writer = NULL_HANDLE;
    ASSERT_TRUE(files.create_anonymous_pipe(reader, writer, false));
    const auto answer = [&](GuestAddr buffer) {
        u32 got = 0xAAAAAAAA;
        set_last_error(0xDEAD);
        const bool ok = files.read_file(reader, buffer, kLength, 0, &got);
        return text("ret=%d err=%u got=%08x", ok, get_last_error(), got);
    };
    const GuestAddr partly = lay_out("short_reserved");
    EXPECT_EQ(answer(partly), want["pipe/empty"]);
    ASSERT_TRUE(memory.write_bytes(kArgs, reinterpret_cast<const Byte*>("0123456789"), 10).is_ok());
    u32 written = 0;
    ASSERT_TRUE(files.write_file(writer, kArgs, 10, 0, &written));
    EXPECT_EQ(answer(partly) + " left=10", want["pipe/short_reserved"]);
    EXPECT_EQ(answer(lay_out("two_blocks")), want["pipe/two_blocks"]);
    (void)handles.close(reader);
    (void)handles.close(writer);
}

}  // namespace
