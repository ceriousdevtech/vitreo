// ShellExecute / ShellExecuteEx on a document whose extension has no
// association, replayed against the winoracle rows in
// tools/oracle_probe/shell_noassoc_probe{,.x86}.expected (interactive desktop
// session) and shell_noassoc_probe.noninteractive{,.x86}.expected (SSH
// session, where the Open With picker cannot start). Every expected value is
// read from those files.
//
// Vitreo has no Open With picker and no error box, so:
//  - a row where Windows started the picker (ui=1) expects the row of the
//    same call where the picker could not start and no box was shown: the
//    non-interactive row of its SEE_MASK_FLAG_NO_UI twin (ShellExecute rows
//    are their own twin: ShellExecute never shows the box);
//  - a row where Windows showed its error box (ownui=1) expects its
//    SEE_MASK_FLAG_NO_UI twin from the same file;
//  - every other row expects itself.
#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "winapi/system/shell32/shell_paths.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/heap/heap.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "capsule/registry/registry.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/host_filesystem.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "core/memory/guest_memory.hpp"

#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <unistd.h>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

using Row = std::map<std::string, std::string>;
using Rows = std::map<std::string, Row>;

Rows load(const std::string& file) {
    std::ifstream in(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/" + file);
    Rows rows;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line[0] == '[') continue;
        std::istringstream words(line);
        std::string name;
        words >> name;
        Row row;
        for (std::string word; words >> word;) {
            const usize eq = word.find('=');
            if (eq != std::string::npos) row[word.substr(0, eq)] = word.substr(eq + 1);
        }
        rows[name] = row;
    }
    return rows;
}

struct Call {
    const char* name;
    bool ex;
    const char* verb;
    u32 mask;
    const char* cls;
    const char* file;  // nullptr = the .vtqz document
    const char* noui_twin;
};

constexpr u32 kNoUi = 0x400, kNoAsync = 0x100, kNoCloseProcess = 0x40,
              kInvokeIdList = 0xC, kAsyncOk = 0x100000, kClassName = 0x1;

// shell_noassoc_probe.c main(), in order.
const Call kCalls[] = {
    {"seW_null", false, nullptr, 0, nullptr, nullptr, "seW_null"},
    {"seW_open", false, "open", 0, nullptr, nullptr, "seW_open"},
    {"seW_edit", false, "edit", 0, nullptr, nullptr, "seW_edit"},
    {"seW_print", false, "print", 0, nullptr, nullptr, "seW_print"},
    {"seW_zzverb", false, "zzverb", 0, nullptr, nullptr, "seW_zzverb"},
    {"seW_openas", false, "openas", 0, nullptr, nullptr, "seW_openas"},
    {"seW_empty", false, "", 0, nullptr, nullptr, "seW_empty"},
    {"seA_null", false, nullptr, 0, nullptr, nullptr, "seA_null"},
    {"seA_open", false, "open", 0, nullptr, nullptr, "seA_open"},
    {"seA_edit", false, "edit", 0, nullptr, nullptr, "seA_edit"},
    {"seA_zzverb", false, "zzverb", 0, nullptr, nullptr, "seA_zzverb"},
    {"seeW_null", true, nullptr, 0, nullptr, nullptr, "seeW_null_noui"},
    {"seeW_null_noui", true, nullptr, kNoUi, nullptr, nullptr, "seeW_null_noui"},
    {"seeW_null_noasync", true, nullptr, kNoAsync, nullptr, nullptr, "seeW_null_noui_noasync"},
    {"seeW_null_noui_noasync", true, nullptr, kNoUi | kNoAsync, nullptr, nullptr,
     "seeW_null_noui_noasync"},
    {"seeW_null_nocp", true, nullptr, kNoCloseProcess, nullptr, nullptr, "seeW_null_noui_nocp"},
    {"seeW_null_noui_nocp", true, nullptr, kNoUi | kNoCloseProcess, nullptr, nullptr,
     "seeW_null_noui_nocp"},
    {"seeW_null_idlist", true, nullptr, kInvokeIdList, nullptr, nullptr, "seeW_null_idlist_noui"},
    {"seeW_null_idlist_noui", true, nullptr, kInvokeIdList | kNoUi, nullptr, nullptr,
     "seeW_null_idlist_noui"},
    {"seeW_null_asyncok", true, nullptr, kAsyncOk, nullptr, nullptr, "seeW_null_asyncok"},
    {"seeW_null_asyncok_noui", true, nullptr, kAsyncOk | kNoUi, nullptr, nullptr,
     "seeW_null_asyncok_noui"},
    {"seeW_edit_asyncok_noui", true, "edit", kAsyncOk | kNoUi, nullptr, nullptr,
     "seeW_edit_asyncok_noui"},
    {"seeW_open", true, "open", 0, nullptr, nullptr, "seeW_open_noui"},
    {"seeW_open_noui", true, "open", kNoUi, nullptr, nullptr, "seeW_open_noui"},
    {"seeW_edit", true, "edit", 0, nullptr, nullptr, "seeW_edit_noui"},
    {"seeW_edit_noui", true, "edit", kNoUi, nullptr, nullptr, "seeW_edit_noui"},
    {"seeW_print_noui", true, "print", kNoUi, nullptr, nullptr, "seeW_print_noui"},
    {"seeW_zzverb", true, "zzverb", 0, nullptr, nullptr, "seeW_zzverb_noui"},
    {"seeW_zzverb_noui", true, "zzverb", kNoUi, nullptr, nullptr, "seeW_zzverb_noui"},
    {"seeW_openas", true, "openas", 0, nullptr, nullptr, "seeW_openas_noui"},
    {"seeW_openas_noui", true, "openas", kNoUi, nullptr, nullptr, "seeW_openas_noui"},
    {"seeW_class_ext", true, nullptr, kClassName, ".vtqz", nullptr, "seeW_class_ext_noui"},
    {"seeW_class_ext_noui", true, nullptr, kClassName | kNoUi, ".vtqz", nullptr,
     "seeW_class_ext_noui"},
    {"seeW_class_other_noui", true, nullptr, kClassName | kNoUi, ".vtqy", nullptr,
     "seeW_class_other_noui"},
    {"seeW_class_progid_noui", true, nullptr, kClassName | kNoUi, "VtqzNoSuch.File", nullptr,
     "seeW_class_progid_noui"},
    {"seeA_null", true, nullptr, 0, nullptr, nullptr, "seeA_null_noui"},
    {"seeA_null_noui", true, nullptr, kNoUi, nullptr, nullptr, "seeA_null_noui"},
    {"seeA_open_noui", true, "open", kNoUi, nullptr, nullptr, "seeA_open_noui"},
    {"seeA_edit_noui", true, "edit", kNoUi, nullptr, nullptr, "seeA_edit_noui"},
    {"seeA_null_nocp", true, nullptr, kNoCloseProcess, nullptr, nullptr, "seeA_null_noui"},
    {"seW_scheme_null", false, nullptr, 0, nullptr, "vtqzscheme://x", "seW_scheme_null"},
    {"seW_scheme_edit", false, "edit", 0, nullptr, "vtqzscheme://x", "seW_scheme_edit"},
    {"seeW_scheme_null_noui", true, nullptr, kNoUi, nullptr, "vtqzscheme://x",
     "seeW_scheme_null_noui"},
    {"seeW_scheme_edit_noui", true, "edit", kNoUi, nullptr, "vtqzscheme://x",
     "seeW_scheme_edit_noui"},
};

class ShellNoAssocTest : public ::testing::Test {
protected:
    capsule::Vfs             vfs;
    windowing::CocoaBridge   bridge;
    GuestMemory              memory;
    HandleTable              handles;
    VirtualMemoryManager     vmm{memory};
    HeapManager              heap_mgr{vmm, memory, handles};
    ComTaskMemoryManager     task_memory{heap_mgr};
    ProcessManager           process_mgr;
    ShellPathManager         mgr{vfs, bridge, memory, process_mgr, task_memory};
    capsule::Registry        registry;
    std::filesystem::path    root;
    usize                    launches = 0;

    void SetUp() override {
        root = std::filesystem::temp_directory_path() /
               ("vitreo-shell-noassoc-" + std::to_string(::getpid()));
        std::error_code error;
        std::filesystem::remove_all(root, error);
        std::filesystem::create_directories(root / "Temp" / "vitreo_noassoc", error);
        std::ofstream(root / "Temp" / "vitreo_noassoc" / "README.vtqz") << "probe\r\n";
        std::ofstream(root / "Temp" / "vitreo_noassoc" / "README.txt") << "probe\r\n";
        std::ofstream(root / "Temp" / "vitreo_noassoc" / "README.chm") << "probe\r\n";
        ASSERT_TRUE(vfs.mount_drive('C',
            std::make_unique<capsule::HostFileSystem>(root.string())).is_ok());
        mgr.set_registry(&registry);
        mgr.set_executable_launcher(
            [this](const std::string&, const std::string&, const std::string&, i32, bool,
                   u32& process_handle, u32& error_code) {
                ++launches;
                process_handle = 0x44;
                error_code = error_codes::ERROR_SUCCESS;
                return true;
            });
        mgr.set_host_url_opener([this](const std::string&) { ++launches; return true; });
    }

    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }

    struct Result { u64 ret; u32 gle; u32 process; };

    Result run(const Call& c, const std::string& file) {
        ShellExecuteUi ui;
        ui.error_ui = c.ex && (c.mask & kNoUi) == 0;
        ui.async_ok = c.ex && (c.mask & kAsyncOk) != 0;
        u32 process = 0x77;
        set_last_error(0xDEAD);
        const u64 ret = mgr.shell_execute(c.verb ? c.verb : "", file, "", "", 1,
                                          c.ex ? &process : nullptr,
                                          (c.mask & 3) == kClassName ? c.cls : "", ui);
        return {ret, get_last_error(), process};
    }
};

class ShellNoAssocOracleTest : public ShellNoAssocTest,
                               public ::testing::WithParamInterface<const char*> {};

TEST_P(ShellNoAssocOracleTest, MatchesWindowsRows) {
    const std::string suffix = GetParam();
    const Rows desktop = load("shell_noassoc_probe" + suffix + ".expected");
    const Rows ssh = load("shell_noassoc_probe.noninteractive" + suffix + ".expected");
    ASSERT_FALSE(desktop.empty());
    ASSERT_FALSE(ssh.empty());
    ASSERT_EQ(desktop.at("hkcr_vtqz").at("rc"), "2");  // .vtqz unregistered on Windows too
    const std::string doc = "C:\\Temp\\vitreo_noassoc\\README.vtqz";
    for (const Call& c : kCalls) {
        SCOPED_TRACE(c.name);
        ASSERT_TRUE(desktop.count(c.name)) << "row missing from the .expected file";
        const Row& seen = desktop.at(c.name);
        const Row* want = &seen;
        if (seen.at("ui") == "1" && !(c.mask & kAsyncOk)) {
            ASSERT_TRUE(ssh.count(c.noui_twin));
            want = &ssh.at(c.noui_twin);
            ASSERT_EQ(want->at("ownui"), "0");
        } else if (seen.at("ownui") == "1") {
            want = &desktop.at(c.noui_twin);
        }
        launches = 0;
        const Result r = run(c, c.file ? c.file : doc);
        EXPECT_EQ(launches, 0u);
        EXPECT_EQ(std::to_string(r.gle), want->at("gle"));
        if (!c.ex) {
            EXPECT_EQ(std::to_string(r.ret), want->at("ret"));
        } else {
            EXPECT_EQ(r.ret > 32 ? "1" : "0", want->at("ok"));
            EXPECT_EQ(std::to_string(r.ret), want->at("inst"));
            EXPECT_EQ(want->at("hproc"), "null");
            EXPECT_EQ(r.process, 0u);
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, ShellNoAssocOracleTest, ::testing::Values("", ".x86"),
                         [](const auto& info) {
                             return std::string(info.param).empty() ? "x64" : "x86";
                         });

// .chm has an in-box association on Windows (hh.exe) that Vitreo does not
// provide: the call fails as for an unregistered type and the UNIMPLEMENTED
// line names the program Windows uses ([inbox] rows of the probe). (.txt,
// the web documents and images have Vitreo's in-box handlers:
// Registry::seed_inbox_document_classes.)
TEST_F(ShellNoAssocTest, MissingInboxHandlerIsNamed) {
    const Rows desktop = load("shell_noassoc_probe.expected");
    const Rows ssh = load("shell_noassoc_probe.noninteractive.expected");
    std::string program;
    {
        std::ifstream in(std::string(VITREO_SOURCE_DIR) +
                         "/tests/oracle_data/shell_noassoc_probe.expected");
        for (std::string line; std::getline(in, line);) {
            if (line.rfind("inbox .chm ", 0) == 0) {
                const usize at = line.find("exe=[");
                program = line.substr(at + 5, line.find(']', at) - at - 5);
            }
        }
    }
    ASSERT_FALSE(program.empty());
    const Call open{"chm", true, nullptr, kNoUi, nullptr, nullptr, nullptr};
    ::testing::internal::CaptureStderr();
    const Result r = run(open, "C:\\Temp\\vitreo_noassoc\\README.chm");
    const std::string log = ::testing::internal::GetCapturedStderr();
    // Where Windows cannot open the type's handler it reports the no-class
    // failure of seeW_null_noui.
    const Row& want = ssh.at("seeW_null_noui");
    EXPECT_EQ(std::to_string(r.ret), want.at("inst"));
    EXPECT_EQ(std::to_string(r.gle), want.at("gle"));
    EXPECT_NE(log.find("[vitreo] UNIMPLEMENTED shell32!ShellExecuteEx: in-box handler for "
                       "'.chm' documents is missing (Windows associates " + program + ")"),
              std::string::npos) << log;
    EXPECT_EQ(launches, 0u);
    (void)desktop;
}

// An unregistered type: the Open With picker Windows would show is named
// (.vtqx: a second unregistered extension, so the once-per-process line is
// not already spent by the oracle rows).
TEST_F(ShellNoAssocTest, MissingPickerIsNamed) {
    std::ofstream(root / "Temp" / "vitreo_noassoc" / "README.vtqx") << "probe\r\n";
    const Call open{"vtqx", true, nullptr, kNoUi, nullptr, nullptr, nullptr};
    ::testing::internal::CaptureStderr();
    (void)run(open, "C:\\Temp\\vitreo_noassoc\\README.vtqx");
    const std::string log = ::testing::internal::GetCapturedStderr();
    EXPECT_NE(log.find("[vitreo] UNIMPLEMENTED shell32!ShellExecuteEx: Open With picker "
                       "(OpenWith.exe) for a '.vtqx' document with no association"),
              std::string::npos) << log;
    EXPECT_EQ(log.find("error box"), std::string::npos) << log;  // SEE_MASK_FLAG_NO_UI
}

// Local web documents (shell_html_probe{,.noninteractive}{,.x86}.expected):
// Windows associates .html/.htm with htmlfile / MSEdgeHTM and .url with
// InternetShortcut, so NULL / open succeed there (42, gle 0, the browser
// started); Vitreo's in-box classes run vitreo_open.exe the same way. Verbs
// the classes do not register (edit, unknown) fail on Windows with 31 /
// 1155, and must fail the same way here.
TEST_F(ShellNoAssocTest, LocalWebDocumentsOpenThroughTheInboxClasses) {
    std::ofstream(root / "Temp" / "vitreo_noassoc" / "ReleaseNotes.html") << "<p>probe</p>\r\n";
    const std::string doc = "C:\\Temp\\vitreo_noassoc\\ReleaseNotes.html";
    for (const char* suffix : {".expected", ".x86.expected", ".noninteractive.expected",
                               ".noninteractive.x86.expected"}) {
        SCOPED_TRACE(suffix);
        const Rows html = load(std::string("shell_html_probe") + suffix);
        ASSERT_FALSE(html.empty());
        for (const char* name : {"seW_edit", "seW_zzverb", "seeW_edit_noui", "seeW_zzverb_noui"}) {
            SCOPED_TRACE(name);
            const Row& want = html.at(name);
            const bool ex = std::string(name).rfind("see", 0) == 0;
            const char* verb = std::string(name).find("edit") != std::string::npos ? "edit" : "zzverb";
            const Call c{name, ex, verb, ex ? kNoUi : 0u, nullptr, nullptr, nullptr};
            const Result r = run(c, doc);
            EXPECT_EQ(std::to_string(r.gle), want.at("gle"));
            EXPECT_EQ(std::to_string(r.ret), want.at(ex ? "inst" : "ret"));
        }
    }
    const Rows ssh = load("shell_html_probe.noninteractive.expected");
    const Row& want = ssh.at("seeW_null_noui");
    mgr.set_environment_lookup([](std::string_view name) -> std::optional<std::string> {
        if (name == "SystemRoot") return std::string("C:\\Windows");
        return std::nullopt;
    });
    for (const char* ext : {"html", "htm", "url"}) {
        SCOPED_TRACE(ext);
        std::ofstream(root / "Temp" / "vitreo_noassoc" / (std::string("page.") + ext)) << "x\r\n";
        const Call open{"open", true, nullptr, kNoUi, nullptr, nullptr, nullptr};
        launches = 0;
        const Result r = run(open, std::string("C:\\Temp\\vitreo_noassoc\\page.") + ext);
        EXPECT_EQ(std::to_string(r.ret), want.at("inst"));
        EXPECT_EQ(std::to_string(r.gle), want.at("gle"));
        EXPECT_EQ(launches, 1u);
    }
}

} // namespace
