/// @file test_file_name_information.cpp
/// @brief NtQueryInformationFile(FileNameInformation) and
///        GetFileInformationByHandleEx(FileNameInfo) for files and pipes, with
///        the answers recorded on Windows 11
///        (tools/oracle_probe/nt_file_name_information_probe.c; x64 = x86).

#include <capsule/vfs/host_filesystem.hpp>
#include <capsule/vfs/vfs.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/kernel32/filesystem/file_ops.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/io/file.hpp>
#include <winapi/system/ntdll/ntdll_ext.hpp>
#include <winapi/system/ntdll/object/handle.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kBuffer = 0x40000, kStatusBlock = 0x40800, kStack = 0x41000;
constexpr u32 kSizes[] = {0, 3, 4, 5, 6, 7, 8, 10, 12, 600};

class FileNameInformationTest : public ::testing::TestWithParam<bool> {
protected:
    GuestMemory memory;
    capsule::Vfs vfs;
    HandleTable handles;
    FileManager files{vfs, handles, memory};
    FileOpsManager file_ops{memory, vfs};
    NtdllExtManager nt;
    std::string root;
    std::map<std::string, std::string> want;   ///< "file nt 8" -> the answer

    void SetUp() override {
        char name[] = "/tmp/vitreo_file_name_XXXXXX";
        ASSERT_NE(::mkdtemp(name), nullptr);
        root = name;
        std::filesystem::create_directory(root + "/VitreoFni");
        std::ofstream(root + "/VitreoFni/a.txt") << "a";
        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root)).is_ok());
        ASSERT_TRUE(memory.map_region(kBuffer, 0x2000, MemoryProtection::ReadWrite).is_ok());
        nt.set_vfs(&vfs);
        nt.set_handle_table(&handles);
        nt.set_file_manager(&files);
        file_ops.set_file_manager(&files);
        handles.set_close_callback([this](Handle h, HandleType type, void* object) {
            return files.on_handle_close(h, type, object);
        });
        std::ifstream file(std::string(VITREO_ORACLE_PROBE_DIR) + "/nt_file_name_information_probe.expected");
        for (std::string line; std::getline(file, line);) {
            // "tag nt|ex size answer", "tag nt null answer" or "tag answer"
            const usize values = std::min(line.find(" status="), line.find(" ret="));
            ASSERT_NE(values, std::string::npos) << line;
            want.emplace(line.substr(0, values), line.substr(values + 1));
        }
        ASSERT_EQ(want.size(), 129u);
    }
    void TearDown() override {
        handles.set_close_callback(nullptr);
        std::filesystem::remove_all(root);
    }

    u32 call(const std::function<void(Marshaler&)>& function, const std::vector<u64>& args) {
        cpu::CpuState cpu;
        if (GetParam()) cpu.init_long_mode();
        else cpu.init_protected_mode();
        cpu.set_sp(kStack);
        u64* registers[] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
        for (usize i = 0; i < args.size(); ++i) {
            if (!GetParam()) (void)memory.write_u32(kStack + 4 + i * 4, static_cast<u32>(args[i]));
            else if (i < 4) *registers[i] = args[i];
            else (void)memory.write_u64(kStack + 8 + i * 8, args[i]);
        }
        Marshaler m(memory);
        m.attach_cpu(cpu);
        function(m);
        return static_cast<u32>(cpu.gpr.rax);
    }
    std::string buffer_text() {
        char out[64];
        std::snprintf(out, sizeof out, "length=%x bytes=", memory.read_u32(kBuffer).value());
        std::string text = out;
        for (u32 i = 4; i < 16; ++i) {
            std::snprintf(out, sizeof out, "%02x", memory.read_u8(kBuffer + i).value());
            text += out;
        }
        return text;
    }
    void fill() {
        for (u32 i = 0; i < 16; ++i) {
            (void)memory.write_u8(kBuffer + i, 0x55);
            (void)memory.write_u8(kStatusBlock + i, 0x55);
        }
    }
    std::string nt_line(Handle h, u32 size, GuestAddr buffer = kBuffer) {
        fill();
        const auto exports = make_ntdll_ext_exports(nt);
        const auto it = std::ranges::find(exports.entries, std::string_view("NtQueryInformationFile"),
                                          &ExportEntry::name);
        EXPECT_NE(it, exports.entries.end());
        const u32 status = call(it->handler, {h, kStatusBlock, buffer, size, 9});
        char out[96];
        std::snprintf(out, sizeof out, "status=%08x iosb=%08x", status, memory.read_u32(kStatusBlock).value());
        std::string text = out;
        if (buffer == 0) return text;
        std::snprintf(out, sizeof out, " info=%x ", memory.read_u32(kStatusBlock + (GetParam() ? 8 : 4)).value());
        return text + out + buffer_text();
    }
    std::string ex_line(Handle h, u32 size) {
        fill();
        set_last_error(0xDEAD);
        const u32 ok = call([this](Marshaler& m) { file_ops.impl_GetFileInformationByHandleEx(m); },
                            {h, 2, kBuffer, size});
        char out[64];
        std::snprintf(out, sizeof out, "ret=%u err=%u ", ok, get_last_error());
        return out + buffer_text();
    }
    void check(const std::string& tag, Handle h) {
        ASSERT_NE(h, INVALID_HANDLE) << tag;
        for (const u32 size : kSizes) {
            const std::string of = std::to_string(size);
            EXPECT_EQ(nt_line(h, size), want[tag + " nt " + of]) << tag << " nt " << size;
            EXPECT_EQ(ex_line(h, size), want[tag + " ex " + of]) << tag << " ex " << size;
        }
        EXPECT_EQ(nt_line(h, 600, 0), want[tag + " nt null"]) << tag;
    }
};

INSTANTIATE_TEST_SUITE_P(Bitness, FileNameInformationTest, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

TEST_P(FileNameInformationTest, FilesDirectoriesAndRoots) {
    constexpr u32 kRead = 0x80000000u, kOpen = 3, kBackupSemantics = 0x02000000u;
    check("file", files.create_file("C:\\VitreoFni\\a.txt", kRead, 7, kOpen, 0));
    check("directory", files.create_file("C:\\VitreoFni\\", kRead, 7, kOpen, kBackupSemantics));
    check("root", files.create_file("C:\\", kRead, 7, kOpen, kBackupSemantics));
}

TEST_P(FileNameInformationTest, Pipes) {
    const Handle server = files.create_named_pipe_server("\\\\.\\pipe\\VitreoFni");
    check("pipe", server);
    const Handle client = files.create_file("\\\\.\\pipe\\VitreoFni", 0xC0000000u, 0, 3, 0);
    check("pipe_client", client);
    (void)handles.close(client);
    (void)handles.close(server);
    Handle reader = NULL_HANDLE, writer = NULL_HANDLE;
    ASSERT_TRUE(files.create_anonymous_pipe(reader, writer, false));
    EXPECT_EQ(nt_line(reader, 600).substr(0, 41), "status=00000000 iosb=00000000 info=4 leng");
    EXPECT_EQ(memory.read_u32(kBuffer).value(), 0u);   // "anonymous ... length=0"
    (void)handles.close(reader);
    (void)handles.close(writer);
}

TEST_P(FileNameInformationTest, HandlesThatAreNoFile) {
    EXPECT_EQ(nt_line(0x7FF0, 600).substr(0, 29), want["bad_handle"]);
    int object = 0;
    const Handle event = handles.allocate(HandleType::Event, &object, 0, 0x1F0003);
    EXPECT_EQ(nt_line(event, 600).substr(0, 29), want["event"]);
    (void)handles.close(event);
}

}  // namespace
