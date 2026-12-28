/// @file test_pipe_name_forms.cpp
/// @brief Every spelling of a pipe name CreateNamedPipe, WaitNamedPipe and
///        CreateFile were given on Windows 11, with the answers recorded there
///        (tools/oracle_probe/pipe_name_forms_probe.c; x64 = x86).

#include <capsule/vfs/host_filesystem.hpp>
#include <capsule/vfs/vfs.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <platform/host_computer_name.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/kernel32/kernel32_ext.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/io/file.hpp>
#include <winapi/system/ntdll/nls/string_conv.hpp>
#include <winapi/system/ntdll/object/handle.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

struct Form {
    const char* tag;
    const char* name;
};
struct OwnForm {
    const char* tag;
    const char* name;
    const char* plain;
};

/// Created, and reached while \\.\pipe\VitreoPnf exists.
constexpr Form kForms[] = {
    {"plain", "\\\\.\\pipe\\VitreoPnf"},
    {"question", "\\\\?\\pipe\\VitreoPnf"},
    {"upper", "\\\\.\\PIPE\\VITREOPNF"},
    {"all_slashes", "//./pipe/VitreoPnf"},
    {"question_slashes", "//?/pipe/VitreoPnf"},
    {"last_slash", "\\\\.\\pipe/VitreoPnf"},
    {"mixed_lead", "\\/.\\pipe\\VitreoPnf"},
    {"mixed_dot", "\\\\./pipe\\VitreoPnf"},
    {"question_last_slash", "\\\\?\\pipe/VitreoPnf"},
    {"double_before_pipe", "\\\\.\\\\pipe\\VitreoPnf"},
    {"double_after_pipe", "\\\\.\\pipe\\\\VitreoPnf"},
    {"double_slash_after_pipe", "\\\\.\\pipe//VitreoPnf"},
    {"dot_part", "\\\\.\\pipe\\.\\VitreoPnf"},
    {"dotdot_part", "\\\\.\\pipe\\x\\..\\VitreoPnf"},
    {"dotdot_over_pipe", "\\\\.\\x\\..\\pipe\\VitreoPnf"},
    {"question_dotdot", "\\\\?\\pipe\\x\\..\\VitreoPnf"},
    {"trailing_dot", "\\\\.\\pipe\\VitreoPnf."},
    {"trailing_space", "\\\\.\\pipe\\VitreoPnf "},
    {"trailing_backslash", "\\\\.\\pipe\\VitreoPnf\\"},
    {"trailing_slash", "\\\\.\\pipe\\VitreoPnf/"},
    {"question_trailing_dot", "\\\\?\\pipe\\VitreoPnf."},
    {"nt_prefix", "\\??\\pipe\\VitreoPnf"},
    {"globalroot", "\\\\.\\GLOBALROOT\\Device\\NamedPipe\\VitreoPnf"},
    {"global", "\\\\.\\Global\\pipe\\VitreoPnf"},
    {"server_dot_unc", "\\\\?\\UNC\\.\\pipe\\VitreoPnf"},
    {"localhost", "\\\\localhost\\pipe\\VitreoPnf"},
    {"leading_space", " \\\\.\\pipe\\VitreoPnf"},
    {"bare", "VitreoPnf"},
    {"bare_pipe", "pipe\\VitreoPnf"},
    {"bare_backslash_pipe", "\\pipe\\VitreoPnf"},
    {"drive", "C:\\pipe\\VitreoPnf"},
    {"other_device", "\\\\.\\VitreoPnf"},
    {"prefix_run_on", "\\\\.\\pipes\\VitreoPnf"},
    {"no_name", "\\\\.\\pipe\\"},
    {"no_name_slash", "//./pipe/"},
    {"device_only", "\\\\.\\pipe"},
    {"empty", ""},
    {"triple_after_pipe", "\\\\.\\pipe\\\\\\VitreoPnf"},
    {"question_no_name", "\\\\?\\pipe\\"},
    {"question_double_after_pipe", "\\\\?\\pipe\\\\VitreoPnf"},
    {"question_device_only", "\\\\?\\pipe"},
    {"question_other_path", "\\\\?\\pipes\\VitreoPnf"},
    {"nt_prefix_slash", "\\??\\pipe/VitreoPnf"},
    {"globalroot_lower", "//./globalroot/device/namedpipe/vitreopnf"},
    {"globalroot_missing", "\\\\.\\GLOBALROOT\\Device\\VitreoNoDevice\\x"},
    {"nul", "\\\\.\\NUL"},
    {"nul_path", "\\\\.\\NUL\\x"},
    {"device_drive", "\\\\.\\C:"},
    {"device_drive_path", "\\\\.\\C:\\VitreoPnf"},
    {"mailslot", "\\\\.\\mailslot\\VitreoPnf"},
    {"localhost_slashes", "//localhost/pipe/VitreoPnf"},
    {"localhost_upper", "\\\\LOCALHOST\\PIPE\\VITREOPNF"},
    {"loopback", "\\\\127.0.0.1\\pipe\\VitreoPnf"},
    {"localhost_share", "\\\\localhost\\VitreoNoShare\\VitreoPnf"},
    {"localhost_unc", "\\\\?\\UNC\\localhost\\pipe\\VitreoPnf"},
    {"localhost_no_name", "\\\\localhost\\pipe\\"},
    {"server_only", "\\\\localhost"},
    {"two_backslashes", "\\\\"},
    {"wrong_dot", "\\\\..\\pipe\\VitreoPnf"},
};

/// Created and reached under themselves.
constexpr OwnForm kOwnForms[] = {
    {"inner_backslash", "\\\\.\\pipe\\VitreoPnf\\a\\b", "//./pipe/VitreoPnf/a/b"},
    {"inner_slash", "\\\\.\\pipe\\VitreoPnf/a/b", "\\\\.\\pipe\\VitreoPnf\\a\\b"},
    {"question_inner_slash", "\\\\?\\pipe\\VitreoPnf/a/b", "\\\\.\\pipe\\VitreoPnf\\a\\b"},
    {"inner_double", "\\\\.\\pipe\\VitreoPnf\\\\a", "\\\\.\\pipe\\VitreoPnf\\a"},
    {"inner_dots", "\\\\.\\pipe\\VitreoPnf.a.b", nullptr},
    {"inner_part_dot", "\\\\.\\pipe\\VitreoPnf.\\a", "\\\\.\\pipe\\VitreoPnf\\a"},
    {"inner_space", "\\\\.\\pipe\\Vitreo Pnf", nullptr},
    {"colon", "\\\\.\\pipe\\VitreoPnf:1", nullptr},
    {"star", "\\\\.\\pipe\\VitreoPnf*", nullptr},
    {"query_mark", "\\\\.\\pipe\\VitreoPnf?", nullptr},
    {"angle_bar_quote", "\\\\.\\pipe\\Vitreo<P>n|f\"", nullptr},
    {"braces", "\\\\.\\pipe\\{VitreoPnf}", nullptr},
    {"non_ascii", "\\\\.\\pipe\\VitreoPnf\u00e9\u4e2d", nullptr},
    {"control_char", "\\\\.\\pipe\\VitreoPnf\001", nullptr},
    {"nul_device", "\\\\.\\pipe\\NUL", nullptr},
    {"only_dot", "\\\\.\\pipe\\.", nullptr},
    {"only_dotdot", "\\\\.\\pipe\\..", nullptr},
    {"question_only_dot", "\\\\?\\pipe\\.", nullptr},
};

constexpr const char* kPlain = "\\\\.\\pipe\\VitreoPnf";
constexpr GuestAddr kRegion = 0x40000, kStack = kRegion + 0x3000, kName = kRegion + 0x100;

class PipeNameForms : public ::testing::TestWithParam<bool> {
protected:
    GuestMemory memory;
    capsule::Vfs vfs;
    HandleTable handles;
    FileManager files{vfs, handles, memory};
    Kernel32ExtManager mgr{memory, vfs};
    DllExports exports;
    std::map<std::string, std::string> want;
    const std::filesystem::path scope =
        std::filesystem::temp_directory_path() / ("pipe-name-forms-" + std::to_string(::getpid()));

    void SetUp() override {
        // Names of this test process only.
        ::setenv("VITREO_IPC_SCOPE", scope.c_str(), 1);
        ASSERT_TRUE(memory.map_region(kRegion, 0x4000, MemoryProtection::ReadWrite).is_ok());
        mgr.set_file_manager(&files);
        handles.set_close_callback([this](Handle h, HandleType type, void* object) {
            return files.on_handle_close(h, type, object);
        });
        exports = create_kernel32_ext_thunks(mgr);
        std::ifstream file(std::string(VITREO_ORACLE_PROBE_DIR) + "/pipe_name_forms_probe.expected");
        for (std::string line; std::getline(file, line);) {
            const usize first = line.find(' ');
            const usize second = first == std::string::npos ? first : line.find(' ', first + 1);
            if (second == std::string::npos) continue;
            want[line.substr(0, second)] = line.substr(second + 1);
        }
        ASSERT_GT(want.size(), 170u);
    }
    void TearDown() override {
        handles.set_close_callback(nullptr);
        ::unsetenv("VITREO_IPC_SCOPE");
        std::error_code ignored;
        std::filesystem::remove_all(scope, ignored);
    }

    u64 call(const char* name, const std::vector<u64>& args) {
        const auto it = std::ranges::find(exports.entries, std::string_view(name), &ExportEntry::name);
        if (it == exports.entries.end()) {
            ADD_FAILURE() << name << " is not exported";
            return 0;
        }
        cpu::CpuState cpu;
        if (GetParam()) {
            cpu.init_long_mode();
            cpu.gpr.rcx = args.size() > 0 ? args[0] : 0;
            cpu.gpr.rdx = args.size() > 1 ? args[1] : 0;
            cpu.gpr.r8 = args.size() > 2 ? args[2] : 0;
            cpu.gpr.r9 = args.size() > 3 ? args[3] : 0;
        } else {
            cpu.init_protected_mode();
        }
        cpu.set_sp(kStack);
        for (usize i = GetParam() ? 4 : 0; i < args.size(); ++i) {
            if (GetParam()) (void)memory.write_u64(kStack + 8 + i * 8, args[i]);
            else (void)memory.write_u32(kStack + 4 + i * 4, static_cast<u32>(args[i]));
        }
        Marshaler m(memory);
        m.attach_cpu(cpu);
        it->handler(m);
        return GetParam() ? cpu.gpr.rax : static_cast<u32>(cpu.gpr.rax);
    }

    GuestAddr put(const std::string& name) {
        const auto wide = utf8_to_utf16(name);
        for (usize i = 0; i < wide.size(); ++i) (void)memory.write_u16(kName + i * 2, wide[i]);
        (void)memory.write_u16(kName + wide.size() * 2, 0);
        return kName;
    }

    /// CreateNamedPipeW(name, duplex | overlapped, 0, 255, ...); 0 on failure.
    Handle make(const std::string& name) {
        set_last_error(4321);
        const u64 h = call("CreateNamedPipeW", {put(name), 0x40000003u, 0, 255, 64, 64, 50, 0});
        const bool failed = h == (GetParam() ? ~u64{0} : u64{0xFFFFFFFFu});
        return failed ? NULL_HANDLE : static_cast<Handle>(h);
    }
    std::string waited(const std::string& name) {
        set_last_error(4321);
        const u64 ok = call("WaitNamedPipeW", {put(name), 50});
        return "wait=" + std::to_string(ok) + "/" + std::to_string(ok ? 0 : get_last_error());
    }
    /// CreateFile's answer: "open=<error>" with the file name of what opened.
    std::string opened(const std::string& name, bool with_name = true) {
        set_last_error(4321);
        const Handle h = files.create_file(name, 0xC0000000u, 0, 3, 0);
        if (h == INVALID_HANDLE) return "open=" + std::to_string(get_last_error());
        std::string out = "open=0";
        if (with_name) out += own_name(h);
        (void)files.close_file(h);
        return out;
    }
    std::string own_name(Handle h) {
        const auto wide = utf8_to_utf16(files.named_pipe_file_name(h).value_or("<none>"));
        std::string out = " name=\"";
        for (usize i = 0; i < std::min<usize>(wide.size(), 24); ++i) {
            if (wide[i] >= 32 && wide[i] < 127) {
                out += static_cast<char>(wide[i]);
            } else {
                char text[12];
                std::snprintf(text, sizeof text, "<%x>", static_cast<unsigned>(wide[i]));
                out += text;
            }
        }
        return out + '"';
    }

    std::string create_line(const std::string& name, const char* plain) {
        const Handle h = make(name);
        if (h == NULL_HANDLE) return "failed " + std::to_string(get_last_error());
        std::string out = "ok " + std::to_string(get_last_error()) + own_name(h);
        out += " " + waited(name) + " " + opened(name);
        if (plain != nullptr) {
            const Handle again = make(name);
            out += " plain=" + opened(plain, false).substr(5);
            if (again != NULL_HANDLE) (void)files.close_file(again);
        }
        (void)files.close_file(h);
        return out;
    }
    std::string reach_line(const std::string& name) {
        const Handle h = make(kPlain);
        EXPECT_NE(h, NULL_HANDLE);
        std::string out = waited(name) + " " + opened(name);
        (void)files.close_file(h);
        return out;
    }
};

INSTANTIATE_TEST_SUITE_P(Bitness, PipeNameForms, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

TEST_P(PipeNameForms, CreateTakesWhatWindowsTakes) {
    for (const Form& form : kForms) {
        EXPECT_EQ(create_line(form.name, kPlain), want["create " + std::string(form.tag)]) << form.tag;
    }
    const std::string machine = "\\\\" + platform::host_computer_name().netbios + "\\pipe\\VitreoPnf";
    EXPECT_EQ(create_line(machine, nullptr), want["create computer_name"]);
}

TEST_P(PipeNameForms, WaitAndOpenReachWhatWindowsReaches) {
    for (const Form& form : kForms) {
        const std::string expected = want["reach " + std::string(form.tag)];
        const bool a_pipe = expected.find("open=0 name=\"\\") != std::string::npos &&
                            expected.find("name=\"\\\"") == std::string::npos;
        const std::string got = reach_line(form.name);
        if (a_pipe || expected.find("wait=0/161") == std::string::npos) {
            // Opening the pipe file system itself (no name) is a directory
            // handle on Windows and is not offered here.
            if (expected.find("wait=0/87") != std::string::npos) {
                EXPECT_EQ(got.substr(0, 9), expected.substr(0, 9)) << form.tag;
                continue;
            }
            EXPECT_EQ(got, expected) << form.tag;
        } else {
            // Not a pipe: the wait's answer, and no pipe from CreateFile.
            EXPECT_EQ(got.substr(0, 10), expected.substr(0, 10)) << form.tag;
            EXPECT_EQ(got.find("VitreoPnf"), std::string::npos) << form.tag << ": " << got;
        }
    }
    const std::string machine = "//" + platform::host_computer_name().netbios + "/pipe/VitreoPnf";
    const Handle h = make(kPlain);
    EXPECT_EQ(waited(machine) + " " + opened(machine, false), want["reach computer_name"]);
    (void)files.close_file(h);
}

TEST_P(PipeNameForms, PartsAndCharactersOfAName) {
    for (const OwnForm& form : kOwnForms) {
        EXPECT_EQ(create_line(form.name, form.plain), want["create " + std::string(form.tag)]) << form.tag;
    }
    for (const char* prefix : {"\\\\.\\pipe\\", "\\\\?\\pipe\\"}) {
        for (const usize length : {240u, 246u, 247u, 248u, 249u, 250u, 251u, 252u, 255u, 256u, 257u, 300u}) {
            const std::string tag = std::string(prefix[2] == '?' ? "length_question_" : "length_") +
                                    std::to_string(length);
            EXPECT_EQ(create_line(prefix + std::string(length, 'n'), nullptr), want["create " + tag]) << tag;
        }
    }
}

TEST_P(PipeNameForms, ArgumentsAreLookedAtInWindowsOrder) {
    struct Case {
        const char* tag;
        const char* name;
        u32 open, mode, count;
    };
    for (const Case& c : {
             Case{"bad_name_bad_mode", "VitreoPnf", 3, 0x100, 1},
             Case{"bad_name_no_instances", "VitreoPnf", 3, 0, 0},
             Case{"bad_name_no_access", "VitreoPnf", 0, 0, 1},
             Case{"no_access", kPlain, 0, 0, 1},
             Case{"no_instances", kPlain, 3, 0, 0},
             Case{"instances_256", kPlain, 3, 0, 256},
             Case{"bad_mode", kPlain, 3, 0x100, 1},
             Case{"message_read_of_bytes", kPlain, 3, 2, 1},
             Case{"bad_open_bits", kPlain, 3 | 4, 0, 1},
             Case{"null_name", nullptr, 3, 0, 1},
             Case{"null_name_no_instances", nullptr, 3, 0, 0},
         }) {
        set_last_error(4321);
        const GuestAddr name = c.name != nullptr ? put(c.name) : 0;
        const u64 h = call("CreateNamedPipeW", {name, c.open, c.mode, c.count, 64, 64, 50, 0});
        EXPECT_EQ(h, GetParam() ? ~u64{0} : u64{0xFFFFFFFFu}) << c.tag;
        EXPECT_EQ("failed " + std::to_string(get_last_error()), want["order " + std::string(c.tag)]) << c.tag;
    }
}

TEST_P(PipeNameForms, AFurtherInstanceSaysThatTheNameExists) {
    const Handle one = make(kPlain);
    ASSERT_NE(one, NULL_HANDLE);
    const Handle two = make("//./pipe/vitreopnf");
    ASSERT_NE(two, NULL_HANDLE);
    // "second_instance ok 183 name=..."
    EXPECT_EQ("183" + own_name(two), want["second_instance ok"]);
    EXPECT_EQ(get_last_error(), error_codes::ERROR_ALREADY_EXISTS);
    (void)files.close_file(two);
    set_last_error(4321);
    const u64 again = call("CreateNamedPipeW", {put("//./pipe/VitreoPnf"), 3 | 0x00080000u, 0, 255, 64, 64, 50, 0});
    EXPECT_EQ(static_cast<u32>(again), 0xFFFFFFFFu);
    EXPECT_EQ(std::to_string(get_last_error()), want["first_only_again failed"]);
    (void)files.close_file(one);
    const u64 first = call("CreateNamedPipeW", {put("//./pipe/VitreoPnf"), 3 | 0x00080000u, 0, 255, 64, 64, 50, 0});
    EXPECT_NE(static_cast<u32>(first), 0xFFFFFFFFu);
    EXPECT_EQ(get_last_error(), error_codes::ERROR_SUCCESS);
    (void)files.close_file(static_cast<Handle>(first));
}

}  // namespace
