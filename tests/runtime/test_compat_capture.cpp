// SPDX-License-Identifier: LGPL-2.1-only

/// Compatibility captures: the capsule capture file, the process filter on
/// the guest image name, the API selection and the buffer formatting.

#include "runtime/diagnostics/api_capture.hpp"
#include "winapi/system/ntdll/io/compat_capture.hpp"

#include "core/memory/guest_memory.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>
#include <vector>

namespace vitreo {
namespace {

namespace capture = winapi::capture;

class CompatCaptureTest : public ::testing::Test {
protected:
    void SetUp() override {
        for (const char* v : {"VITREO_CAPTURE_DIR", "VITREO_CAPTURE_PROCESS", "VITREO_CAPTURE_PIPE",
                              "VITREO_CAPTURE_OPENS", "VITREO_CAPTURE_APIS", "VITREO_CAPTURE_FILES",
                              "VITREO_CAPTURE_CONFIG", "VITREO_CAPTURE_PIPE_BYTES",
                              "VITREO_CAPTURE_CMDLINE_APPEND", "VITREO_CAPTURE_CMDLINE_APPEND_MATCH"}) {
            ::unsetenv(v);
        }
        dir_ = std::filesystem::temp_directory_path() /
               ("compat-capture-" + std::to_string(::getpid()));
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_);
    }
    void TearDown() override {
        capture::reset_for_tests();
        std::filesystem::remove_all(dir_);
    }
    std::filesystem::path dir_;
};

TEST_F(CompatCaptureTest, ProcessFilterMatchesGuestImageOrHostName) {
    // Game2.exe runs in the "My Game Two" app bundle: a filter of
    // "Game2" must catch it by its image name.
    EXPECT_TRUE(capture::process_matches("Game2", "My Game Two", "Game2.exe"));
    EXPECT_FALSE(capture::process_matches("Game2", "My Game Two", ""));
    EXPECT_TRUE(capture::process_matches("steam, launcher", "Example Launcher", "Launcher.exe"));
    EXPECT_FALSE(capture::process_matches("PlayGame2", "Steam", "steam.exe"));
    EXPECT_TRUE(capture::process_matches("", "anything", "x.exe"));
}

TEST_F(CompatCaptureTest, CaptureFileConfiguresAProcessWithoutEnvironment) {
    const std::string text = "# capsule capture\n dir = " + dir_.string() +
                             "\nprocess = Game2,Launcher\nopens=1\npipe = Game2Launcher_Pipe\n"
                             "apis = GetVolumeInformationW, BCrypt*\n";
    capture::configure_from_text(text, "Game2.exe");
    EXPECT_EQ(capture::directory(), dir_.string());
    EXPECT_TRUE(capture::opens_enabled());
    EXPECT_TRUE(capture::pipe_enabled("\\\\.\\pipe\\Game2Launcher_Pipe"));
    EXPECT_FALSE(capture::pipe_enabled("\\\\.\\pipe\\other"));
    EXPECT_EQ(capture::setting("apis"), "GetVolumeInformationW, BCrypt*");

    capture::write_line("apis", "hello");
    const auto log = dir_ / ("Game2.exe." + std::to_string(::getpid()) + ".apis.log");
    std::ifstream f(log);
    ASSERT_TRUE(f.good()) << log;
    std::stringstream ss;
    ss << f.rdbuf();
    EXPECT_NE(ss.str().find("hello\n"), std::string::npos);
}

TEST_F(CompatCaptureTest, ProcessOutsideTheFilterDoesNotCapture) {
    capture::configure_from_text("dir=" + dir_.string() + "\nprocess=Game2\nopens=1\n", "steam.exe");
    EXPECT_TRUE(capture::directory().empty());
    EXPECT_FALSE(capture::opens_enabled());
}

TEST_F(CompatCaptureTest, SpawnedChildIsFilteredByItsWindowsImageName) {
    capture::configure_from_text("dir=" + dir_.string() + "\nprocess=Game2\n",
                                 "vitreo_launch_1_2.exe");
    capture::set_guest_image_name("Game2.exe");
    EXPECT_EQ(capture::directory(), dir_.string());
}

TEST_F(CompatCaptureTest, EnvironmentOverridesTheFile) {
    ::setenv("VITREO_CAPTURE_APIS", "GetComputerNameExW", 1);
    capture::configure_from_text("dir=" + dir_.string() + "\napis=BCrypt*\n", "a.exe");
    EXPECT_EQ(capture::setting("apis"), "GetComputerNameExW");
    ::unsetenv("VITREO_CAPTURE_APIS");
}

TEST_F(CompatCaptureTest, ConfigureReadsTheCapsuleFile) {
    {
        std::ofstream f(dir_ / "vitreo-capture.conf");
        f << "dir=" << dir_.string() << "\nfiles=cfg.dat\n";
    }
    capture::configure(dir_.string(), "Launcher.exe");
    EXPECT_EQ(capture::directory(), dir_.string());
    EXPECT_TRUE(capture::file_watch_matches("C:\\Users\\x\\Profiles\\F2E5FD75\\cfg.dat"));
    EXPECT_FALSE(capture::file_watch_matches("C:\\Windows\\win.ini"));
    capture::watch_handle(0x123c, "cfg.dat");
    std::string p;
    EXPECT_TRUE(capture::watched_handle(0x123c, &p));
    EXPECT_EQ(p, "cfg.dat");
    capture::unwatch_handle(0x123c);
    EXPECT_FALSE(capture::watched_handle(0x123c));
}

TEST_F(CompatCaptureTest, CmdlineAppendAppliesOnlyToMatchingCommandLines) {
    capture::configure_from_text(
        "cmdline_append = --enable-logging --v=1\n"
        "cmdline_append_match = LauncherHelper.exe\n",
        "LauncherHelper.exe");
    EXPECT_EQ(capture::apply_cmdline_append("\"C:\\LH\\LauncherHelper.exe\" --type=renderer"),
              "\"C:\\LH\\LauncherHelper.exe\" --type=renderer --enable-logging --v=1");
    EXPECT_EQ(capture::apply_cmdline_append("\"C:\\L\\Launcher.exe\" -x"), "\"C:\\L\\Launcher.exe\" -x");
    // No match key: never applies.
    capture::configure_from_text("cmdline_append = --v=1\n", "LauncherHelper.exe");
    EXPECT_EQ(capture::apply_cmdline_append("LauncherHelper.exe"), "LauncherHelper.exe");
}

TEST_F(CompatCaptureTest, PipeFilterTakesSeveralNamesAndCapsTheDump) {
    capture::configure_from_text("dir=" + dir_.string() + "\npipe = Game2Launcher_Pipe, example_gameinst\n",
                                 "Game2.exe");
    EXPECT_TRUE(capture::pipe_capture_on());
    EXPECT_TRUE(capture::pipe_enabled("\\\\.\\pipe\\Game2Launcher_Pipe"));
    EXPECT_TRUE(capture::pipe_enabled("\\\\.\\pipe\\chrome.EXAMPLE_GAMEINST_0"));
    EXPECT_FALSE(capture::pipe_enabled("\\\\.\\pipe\\chrome.example_launcher_0"));
    EXPECT_EQ(capture::pipe_dump_limit(1000), 256u);
    EXPECT_EQ(capture::pipe_dump_limit(10), 10u);
    capture::configure_from_text("dir=" + dir_.string() + "\npipe=x\npipe_bytes=0\n", "Game2.exe");
    EXPECT_EQ(capture::pipe_dump_limit(1000), 1000u);
}

TEST_F(CompatCaptureTest, NoPipeSettingCapturesNoPipe) {
    capture::configure_from_text("dir=" + dir_.string() + "\nopens=1\n", "Game2.exe");
    EXPECT_FALSE(capture::pipe_capture_on());
    EXPECT_FALSE(capture::pipe_enabled("\\\\.\\pipe\\anything"));
}

TEST_F(CompatCaptureTest, PipeApisFollowHandlesEventsAndWaits) {
    capture::configure_from_text("dir=" + dir_.string() + "\npipe=example_gameinst\n", "Game2.exe");
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(0x10000, 0x1000, MemoryProtection::ReadWrite).is_ok());
    const char16_t name[] = u"\\\\.\\pipe\\chrome.example_gameinst_0";
    ASSERT_TRUE(memory.write_bytes(0x10000, reinterpret_cast<const Byte*>(name), sizeof name).is_ok());
    const char16_t other[] = u"\\\\.\\pipe\\unrelated";
    ASSERT_TRUE(memory.write_bytes(0x10100, reinterpret_cast<const Byte*>(other), sizeof other).is_ok());

    // CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX|FILE_FLAG_OVERLAPPED|FIRST_INSTANCE,
    //                  PIPE_TYPE_MESSAGE|PIPE_READMODE_MESSAGE, 1, 4096, 4096, 5000) -> 0x2a0.
    diagnostics::ApiCaptureCall call;
    u64 create[10]{0x10000, 0x40080003, 0x6, 1, 4096, 4096, 5000, 0, 0, 0};
    ASSERT_TRUE(diagnostics::api_capture_pipe_begin(call, "kernel32!CreateNamedPipeW", create,
                                                    true, memory));
    std::string line = diagnostics::api_capture_pipe_end(call, 0x2a0, 0, true, memory);
    EXPECT_NE(line.find("createnamedpipew name=\"\\\\.\\pipe\\chrome.example_gameinst_0\""),
              std::string::npos) << line;
    EXPECT_NE(line.find("open=0x40080003 mode=0x6 max=1"), std::string::npos) << line;
    std::string label;
    ASSERT_TRUE(capture::pipe_object(0x2a0, &label));
    EXPECT_EQ(label, "srv \\\\.\\pipe\\chrome.example_gameinst_0");

    // An unrelated pipe is not followed.
    diagnostics::ApiCaptureCall other_call;
    u64 create_other[10]{0x10100, 3, 0, 1, 0, 0, 0, 0, 0, 0};
    EXPECT_FALSE(diagnostics::api_capture_pipe_begin(other_call, "CreateNamedPipeW", create_other,
                                                     true, memory));

    // ReadFile(h, buf, 512, &n, &ov) pending: OVERLAPPED at 0x10200,
    // Internal=STATUS_PENDING, hEvent=0x2b0 (x64 offset 24).
    ASSERT_TRUE(memory.write_u32(0x10200, 0x103).is_ok());
    ASSERT_TRUE(memory.write_u32(0x10218, 0x2b0).is_ok());
    ASSERT_TRUE(memory.write_u32(0x10300, 0).is_ok());
    u64 read[10]{0x2a0, 0x10400, 512, 0x10300, 0x10200, 0, 0, 0, 0, 0};
    ASSERT_TRUE(diagnostics::api_capture_pipe_begin(call, "kernel32!ReadFile", read, true, memory));
    line = diagnostics::api_capture_pipe_end(call, 0, 997, true, memory);
    EXPECT_NE(line.find("readfile h=0x2a0 [srv "), std::string::npos) << line;
    EXPECT_NE(line.find("req=512 xfer=0 ov=0x10200{st=0x103 n=0 ev=0x2b0}"), std::string::npos)
        << line;
    EXPECT_NE(line.find("-> 0x0 gle=997"), std::string::npos) << line;
    ASSERT_TRUE(capture::pipe_object(0x2b0, &label));
    EXPECT_EQ(label.rfind("ev srv ", 0), 0u) << label;

    // A wait on that event is followed (enter line, then the result); a wait
    // on anything else is not.
    u64 wait[10]{0x2b0, 0xffffffff, 0, 0, 0, 0, 0, 0, 0, 0};
    ASSERT_TRUE(diagnostics::api_capture_pipe_begin(call, "WaitForSingleObject", wait, true, memory));
    line = diagnostics::api_capture_pipe_end(call, 0x102, 0, true, memory);
    EXPECT_NE(line.find("waitforsingleobject on=0x2b0[ev srv "), std::string::npos) << line;
    u64 wait_other[10]{0x999, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    EXPECT_FALSE(diagnostics::api_capture_pipe_begin(call, "WaitForSingleObject", wait_other,
                                                     true, memory));
    // WaitForMultipleObjects(2, {0x999, 0x2b0}, ...).
    ASSERT_TRUE(memory.write_u64(0x10500, 0x999).is_ok());
    ASSERT_TRUE(memory.write_u64(0x10508, 0x2b0).is_ok());
    u64 waitn[10]{2, 0x10500, 0, 100, 0, 0, 0, 0, 0, 0};
    ASSERT_TRUE(diagnostics::api_capture_pipe_begin(call, "WaitForMultipleObjects", waitn, true,
                                                    memory));
    line = diagnostics::api_capture_pipe_end(call, 0x1, 0, true, memory);
    EXPECT_NE(line.find("on=0x999,0x2b0[ev srv "), std::string::npos) << line;

    // CloseHandle forgets the pipe handle.
    u64 close[10]{0x2a0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    ASSERT_TRUE(diagnostics::api_capture_pipe_begin(call, "CloseHandle", close, true, memory));
    (void)diagnostics::api_capture_pipe_end(call, 1, 0, true, memory);
    EXPECT_FALSE(capture::pipe_object(0x2a0));
    capture::forget_pipe_object(0x2b0);
    capture::forget_pipe_object(0x10200);

    // Everything went to the pipe log, blocking calls with an enter line first.
    const auto log = dir_ / ("Game2.exe." + std::to_string(::getpid()) + ".pipe.log");
    std::ifstream f(log);
    ASSERT_TRUE(f.good()) << log;
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();
    const usize enter = text.find("enter readfile h=0x2a0");
    const usize done = text.find(" readfile h=0x2a0");
    EXPECT_NE(enter, std::string::npos) << text;
    EXPECT_LT(enter, done);
    EXPECT_NE(text.find("enter waitforsingleobject on=0x2b0"), std::string::npos) << text;
    EXPECT_EQ(text.find("unrelated"), std::string::npos) << text;
}

TEST_F(CompatCaptureTest, PipeDumpIsTruncatedButKeepsTheLength) {
    capture::configure_from_text("dir=" + dir_.string() + "\npipe=gameinst\npipe_bytes=16\n",
                                 "Launcher.exe");
    std::vector<u8> data(40, 'A');
    capture::record_pipe("write", "\\\\.\\pipe\\chrome.example_gameinst_0", 0x10, data.data(),
                         data.size());
    const auto log = dir_ / ("Launcher.exe." + std::to_string(::getpid()) + ".pipe.log");
    std::ifstream f(log);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();
    EXPECT_NE(text.find("len=40 (truncated)"), std::string::npos) << text;
    EXPECT_NE(text.find("  000000 "), std::string::npos) << text;
    EXPECT_EQ(text.find("  000010 "), std::string::npos) << text;
}

TEST(ApiCapture, ListMatchesExportLeafAndPrefix) {
    EXPECT_TRUE(diagnostics::api_capture_list_matches("BCrypt*, GetVolumeInformationW",
                                                      "bcrypt!BCryptDecrypt"));
    EXPECT_TRUE(diagnostics::api_capture_list_matches("BCrypt*, GetVolumeInformationW",
                                                      "kernel32!GetVolumeInformationW"));
    EXPECT_FALSE(diagnostics::api_capture_list_matches("BCrypt*, GetVolumeInformationW",
                                                       "GetVolumeInformationA"));
    EXPECT_FALSE(diagnostics::api_capture_list_matches("", "BCryptDecrypt"));
}

TEST(ApiCapture, FormatsIdentityOutputsAndHashesCryptoBuffers) {
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(0x10000, 0x1000, MemoryProtection::ReadWrite).is_ok());
    // GetVolumeInformationW(root, name, cch, &serial, ...): serial 0x1234ABCD.
    const char16_t root[] = u"C:\\";
    ASSERT_TRUE(memory.write_bytes(0x10000, reinterpret_cast<const Byte*>(root), sizeof root).is_ok());
    ASSERT_TRUE(memory.write_u32(0x10100, 0x1234ABCD).is_ok());
    u64 args[10]{0x10000, 0, 0, 0x10100, 0, 0, 0, 0, 0, 0};
    EXPECT_EQ(diagnostics::api_capture_format_inputs("kernel32!GetVolumeInformationW", args,
                                                     false, true, memory),
              " a0=L\"C:\\\"");
    EXPECT_EQ(diagnostics::api_capture_format_outputs("kernel32!GetVolumeInformationW", args, 1,
                                                      false, true, memory),
              " a3=4:cdab3412");

    // BCryptDecrypt input (ptr 1, len 2) and output (ptr 6, *pcbResult at 8):
    // lengths and hashes, never the bytes.
    const u8 cipher[4] = {1, 2, 3, 4};
    ASSERT_TRUE(memory.write_bytes(0x10200, cipher, 4).is_ok());
    ASSERT_TRUE(memory.write_bytes(0x10300, cipher, 4).is_ok());
    ASSERT_TRUE(memory.write_u32(0x10400, 4).is_ok());
    u64 dec[10]{0x1, 0x10200, 4, 0, 0, 0, 0x10300, 16, 0x10400, 0};
    const u64 h = diagnostics::api_capture_fnv64(cipher, 4);
    char want[64];
    std::snprintf(want, sizeof want, " a1=4#%016llx", static_cast<unsigned long long>(h));
    EXPECT_EQ(diagnostics::api_capture_format_inputs("BCryptDecrypt", dec, true, true, memory), want);
    std::snprintf(want, sizeof want, " a6=4#%016llx", static_cast<unsigned long long>(h));
    EXPECT_EQ(diagnostics::api_capture_format_outputs("BCryptDecrypt", dec, 0, true, true, memory),
              want);
}

TEST(ApiCapture, DwordLengthIgnoresTheStackSlotsUpperHalf) {
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(0x10000, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.write_u32(0x10000, 0x04030201).is_ok());
    // DeviceIoControl out buffer (4) with nOutBufferSize (5) = 4 under garbage.
    u64 args[10]{0, 0, 0, 0, 0x10000, 0x5d3e000000000004ull, 0, 0, 0, 0};
    EXPECT_EQ(diagnostics::api_capture_format_outputs("DeviceIoControl", args, 1, false, true,
                                                      memory),
              " a4=4:01020304");
}

TEST(ApiCapture, Fnv64KnownVector) {
    const u8 a[1] = {'a'};
    EXPECT_EQ(diagnostics::api_capture_fnv64(a, 1), 0xaf63dc4c8601ec8cull);
}

} // namespace
} // namespace vitreo
