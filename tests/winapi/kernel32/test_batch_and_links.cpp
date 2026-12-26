/// @file test_batch_and_links.cpp
/// @brief CreateProcess's batch-file command line and CreateHardLinkW/A with
///        relative names after SetCurrentDirectory.
///
/// Expected values are Windows 11's own, recorded on winoracle:
///  * tools/oracle_probe/batch_process_probe.c
///    (tests/oracle_data/batch_process_probe{32,64}.expected): the "cp" rows
///    and the %cmdcmdline% each started interpreter reported;
///  * tools/oracle_probe/link_relative_probe.c
///    (tests/oracle_data/link_relative_probe{32,64}.expected).

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "capsule/vfs/host_filesystem.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/process/batch_command_line.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

std::vector<std::string> expected_lines(const std::string& name) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + name);
    EXPECT_TRUE(in.good()) << name;
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

/// The probe's text normalization: CR, LF and TAB printed as \r \n \t.
std::string probe_text(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '\r') out += "\\r";
        else if (c == '\n') out += "\\n";
        else if (c == '\t') out += "\\t";
        else out += c;
    }
    return out;
}

/// label -> the interpreter command line the batch file (or the fake
/// interpreter) recorded for that "cp" row.
std::map<std::string, std::string> recorded_command_lines(const std::string& file) {
    std::map<std::string, std::string> out;
    std::string label;
    for (const std::string& line : expected_lines(file)) {
        if (line.rfind("cp\t", 0) == 0) {
            label = line.substr(3, line.find('\t', 3) - 3);
            continue;
        }
        for (const std::string prefix : {"  out=[cmd=[", "  out=[comspec_child=["}) {
            if (label.empty() || line.rfind(prefix, 0) != 0) continue;
            const std::string rest = line.substr(prefix.size());
            const auto end = prefix.find("comspec") != std::string::npos ? rest.rfind("]]")
                                                                         : rest.find("]\\r\\n");
            out[label] = rest.substr(0, end);
            label.clear();
        }
    }
    return out;
}

struct BatchCase {
    const char* label;
    const char* comspec;
    std::optional<std::string> app;
    std::optional<std::string> cmd;
    const char* module;  ///< the module token the search took (app NULL)
};

}  // namespace

TEST(BatchCommandLine, BatchExtensionsAreCaseInsensitive) {
    EXPECT_TRUE(is_batch_file_name("C:\\d\\t.bat"));
    EXPECT_TRUE(is_batch_file_name("C:\\d\\T.BAT"));
    EXPECT_TRUE(is_batch_file_name("sub\\s.Cmd"));
    EXPECT_TRUE(is_batch_file_name(".bat"));
    EXPECT_FALSE(is_batch_file_name("C:\\d\\t.txt"));
    EXPECT_FALSE(is_batch_file_name("C:\\d.bat\\t"));
    EXPECT_FALSE(is_batch_file_name("C:\\d\\t"));
    EXPECT_FALSE(is_batch_file_name("C:\\d\\t.bat.exe"));
}

TEST(BatchCommandLine, InterpreterCommandLineMatchesWindows) {
    const char* kComspec = "<COMSPEC>";
    const char* kFakeSpace = "<D>\\sp ace\\fake_cmd.exe";
    const std::vector<BatchCase> cases = {
        {"w_cmd_full", kComspec, std::nullopt, "<D>\\t.bat a \"b c\"", "<D>\\t.bat"},
        {"w_cmd_quoted", kComspec, std::nullopt, "\"<D>\\t.bat\" a", "<D>\\t.bat"},
        {"w_cmd_relative", kComspec, std::nullopt, "t.bat x", "t.bat"},
        {"w_cmd_only_name", kComspec, std::nullopt, "<D>\\t.bat", "<D>\\t.bat"},
        {"w_app_nullcmd", kComspec, "<D>\\t.bat", std::nullopt, ""},
        {"w_app_cmd_name", kComspec, "<D>\\t.bat", "t.bat p q", ""},
        {"w_app_cmd_quoted_full", kComspec, "<D>\\t.bat", "\"<D>\\t.bat\" a", ""},
        {"w_app_cmd_empty", kComspec, "<D>\\t.bat", "", ""},
        {"w_app_relative", kComspec, "t.bat", std::nullopt, ""},
        {"w_cmd_cmdext", kComspec, std::nullopt, "<D>\\t.cmd a", "<D>\\t.cmd"},
        {"w_cmd_space_unquoted", kComspec, std::nullopt, "<D>\\sp ace\\t.bat a", "<D>\\sp ace\\t.bat"},
        {"w_cmd_space_quoted", kComspec, std::nullopt, "\"<D>\\sp ace\\t.bat\" a", "<D>\\sp ace\\t.bat"},
        {"w_cmd_upper", kComspec, std::nullopt, "<D>\\T.BAT a", "<D>\\T.BAT"},
        {"w_cmd_amp", kComspec, std::nullopt, "<D>\\t.bat a&>><D>\\inj.txt echo inj", "<D>\\t.bat"},
        {"w_cmd_unbalanced", kComspec, std::nullopt, "<D>\\t.bat \"a b", "<D>\\t.bat"},
        {"w_suspended", kComspec, std::nullopt, "<D>\\t.bat s", "<D>\\t.bat"},
        {"w_cmd_quoted_only", kComspec, std::nullopt, "\"<D>\\t.bat\"", "<D>\\t.bat"},
        {"w_cmd_quoted_quotedarg", kComspec, std::nullopt, "\"<D>\\t.bat\" \"x y\"", "<D>\\t.bat"},
        {"w_cmd_quotedarg", kComspec, std::nullopt, "<D>\\t.bat \"x y\"", "<D>\\t.bat"},
        {"w_cmd_trailing_space", kComspec, std::nullopt, "<D>\\t.bat a  ", "<D>\\t.bat"},
        {"w_cmd_tab", kComspec, std::nullopt, "<D>\\t.bat\ta", "<D>\\t.bat"},
        {"w_app_space_nullcmd", kComspec, "<D>\\sp ace\\t.bat", std::nullopt, ""},
        {"w_app_upper", kComspec, "<D>\\T.BAT", "T.BAT u", ""},
        {"w_app_dot_relative", kComspec, ".\\t.bat", std::nullopt, ""},
        {"w_cmd_path_search", kComspec, std::nullopt, "pathbat.bat k", "pathbat.bat"},
        {"w_cmd_dir_relative", kComspec, std::nullopt, "sub\\s.bat r", "sub\\s.bat"},
        {"w_no_comspec", kComspec, std::nullopt, "<D>\\t.bat a", "<D>\\t.bat"},
        {"w_fake_comspec_space", kFakeSpace, std::nullopt, "<D>\\t.bat a \"b\"", "<D>\\t.bat"},
        {"w_fake_comspec_app", kFakeSpace, "<D>\\t.bat", std::nullopt, ""},
        {"w_relative_comspec", "fake_cmd.exe", std::nullopt, "<D>\\t.bat a", "<D>\\t.bat"},
        {"a_cmd_full", kComspec, std::nullopt, "<D>\\t.bat a \"b c\"", "<D>\\t.bat"},
        {"a_app_nullcmd", kComspec, "<D>\\t.bat", std::nullopt, ""},
    };
    for (const char* file : {"batch_process_probe64.expected", "batch_process_probe32.expected"}) {
        SCOPED_TRACE(file);
        const auto recorded = recorded_command_lines(file);
        for (const BatchCase& c : cases) {
            const auto it = recorded.find(c.label);
            ASSERT_NE(it, recorded.end()) << c.label;
            const std::string got = batch_interpreter_command_line(
                c.comspec, c.app.has_value(), c.app.value_or(""), c.cmd.value_or(""), c.module);
            EXPECT_EQ(probe_text(got), it->second) << c.label;
        }
    }
}

namespace {

/// CreateHardLinkW/A through the kernel32 handler, x86 stdcall layout.
struct LinkHarness {
    std::filesystem::path root;
    GuestMemory memory;
    capsule::Vfs vfs;
    Kernel32ExtManager mgr{memory, vfs};
    DllExports exports = create_kernel32_ext_thunks(mgr);
    cpu::CpuState cpu;
    Marshaler m{memory};
    static constexpr GuestAddr kStack = 0x80000;
    static constexpr GuestAddr kNew = 0x90000;
    static constexpr GuestAddr kOld = 0x91000;

    LinkHarness() {
        char tmpl[] = "/tmp/vitreo_links_XXXXXX";
        root = ::mkdtemp(tmpl);
        std::filesystem::create_directories(root / "lr" / "sub");
        std::ofstream(root / "lr" / "sub" / "t.txt") << "target";
        EXPECT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root)).is_ok());
        vfs.set_cwd("C:\\lr");
        EXPECT_TRUE(memory.map_region(0x1000, 0x100000, MemoryProtection::ReadWrite).is_ok());
        cpu.init_protected_mode();
        cpu.set_sp(kStack);
        m.attach_cpu(cpu);
    }
    ~LinkHarness() { std::error_code ec; std::filesystem::remove_all(root, ec); }

    std::pair<u32, u32> link(bool wide, const char* created, const char* existing) {
        const auto put = [&](GuestAddr at, const char* s) {
            for (usize i = 0;; ++i) {
                const u16 c = static_cast<u8>(s[i]);
                if (wide) (void)memory.write_u16(at + 2 * i, c);
                else (void)memory.write_u8(at + i, static_cast<u8>(c));
                if (c == 0) break;
            }
        };
        if (created) put(kNew, created);
        if (existing) put(kOld, existing);
        (void)memory.write_u32(kStack, 0xDEADBEEF);
        (void)memory.write_u32(kStack + 4, created ? kNew : 0);
        (void)memory.write_u32(kStack + 8, existing ? kOld : 0);
        (void)memory.write_u32(kStack + 12, 0);
        set_last_error(0xDEAD);
        const char* name = wide ? "CreateHardLinkW" : "CreateHardLinkA";
        for (const auto& e : exports.entries) {
            if (e.name == name) { e.handler(m); break; }
        }
        return {static_cast<u32>(cpu.gpr.rax), get_last_error()};
    }
    std::string content(const char* rel) {
        std::ifstream in(root / "lr" / rel);
        return std::string(std::istreambuf_iterator<char>(in), {});
    }
};

std::map<std::string, std::pair<u32, u32>> link_rows(const std::string& file) {
    std::map<std::string, std::pair<u32, u32>> out;
    for (const std::string& line : expected_lines(file)) {
        const auto ret = line.find(" ret=");
        const auto err = line.find(" err=");
        if (ret == std::string::npos || err == std::string::npos) continue;
        out[line.substr(0, ret)] = {
            static_cast<u32>(std::strtoul(line.substr(ret + 5, 8).c_str(), nullptr, 16)),
            static_cast<u32>(std::strtoul(line.substr(err + 5, 8).c_str(), nullptr, 16))};
    }
    return out;
}

}  // namespace

TEST(CreateHardLink, RelativeNamesResolveAgainstTheCurrentDirectory) {
    for (const char* file : {"link_relative_probe64.expected", "link_relative_probe32.expected"}) {
        SCOPED_TRACE(file);
        const auto rows = link_rows(file);
        LinkHarness h;
        const auto check = [&](const char* key, bool wide, const char* created,
                               const char* existing) {
            const auto it = rows.find(key);
            ASSERT_NE(it, rows.end()) << key;
            const auto [ret, err] = h.link(wide, created, existing);
            EXPECT_EQ(ret, it->second.first) << key;
            // Success leaves the primed last error (0xDEAD) as Windows does.
            EXPECT_EQ(err, it->second.second) << key;
        };
        check("hard_rel_rel", true, "h1.txt", "sub\\t.txt");
        EXPECT_EQ(h.content("h1.txt"), "target");
        check("hard_dot_rel", true, ".\\sub\\h2.txt", ".\\sub\\t.txt");
        EXPECT_EQ(h.content("sub/h2.txt"), "target");
        check("hard_parent_rel", true, "sub\\h3.txt", "..\\lr\\sub\\t.txt");
        EXPECT_EQ(h.content("sub/h3.txt"), "target");
        check("hard_drive_rel", false, "sub\\h4.txt", "sub\\t.txt");
        EXPECT_EQ(h.content("sub/h4.txt"), "target");
        check("hard_exists", true, "h1.txt", "sub\\t.txt");
        check("hard_missing", true, "h5.txt", "sub\\missing.txt");
        check("hard_missing_dir", true, "nodir\\h6.txt", "sub\\t.txt");
        check("hard_dir_target", true, "h7", "sub");
        check("hard_null_new", true, nullptr, "sub\\t.txt");
        check("hard_null_existing", true, "h9.txt", nullptr);
    }
}
