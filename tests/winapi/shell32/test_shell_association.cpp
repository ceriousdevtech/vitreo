// ShellExecute through HKCR associations. Expected command lines, return
// values and last errors are the Windows measurements in
// tools/oracle_probe/shell_assoc_probe.expected (Windows 10.0.26200, x86 and
// x64 identical); the probe's child printed its GetCommandLineW, which is
// "\"<program>\" " followed by the parameters the launcher receives here.
#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "winapi/system/shell32/shell_paths.hpp"
#include "winapi/system/shell32/shell_association.hpp"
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
#include <optional>
#include <string>
#include <vector>

#include <unistd.h>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr u64 kOk = 42;
constexpr u32 kNoClassLastError = 0x80004021u;
constexpr u32 kErrorNoAssociation = 1155;
constexpr const char* kChild = "C:\\Probe\\shell_assoc_child.exe";

class ShellAssociationTest : public ::testing::Test {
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

    struct Launch {
        std::string path, parameters, directory;
        bool elevation = false;
    };
    std::vector<Launch> launches;
    std::vector<std::string> host_opened;

    void SetUp() override {
        root = std::filesystem::temp_directory_path() /
               ("vitreo-shell-association-" +
                std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()) +
                "-" + std::to_string(::getpid()));
        std::error_code error;
        std::filesystem::remove_all(root, error);
        std::filesystem::create_directories(root / "long dir name", error);
        ASSERT_TRUE(vfs.mount_drive('C',
            std::make_unique<capsule::HostFileSystem>(root.string())).is_ok());
        mgr.set_registry(&registry);
        mgr.set_executable_launcher(
            [this](const std::string& path, const std::string& parameters,
                   const std::string& directory, i32, bool elevation,
                   u32& process_handle, u32& error_code) {
                launches.push_back({path, parameters, directory, elevation});
                process_handle = 0x44;
                error_code = error_codes::ERROR_SUCCESS;
                return true;
            });
        mgr.set_host_url_opener([this](const std::string& url) {
            host_opened.push_back(url);
            return true;
        });
    }

    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }

    void set(capsule::RegHandle hive, const std::wstring& path, const std::wstring& name,
             const std::wstring& value, capsule::RegType type = capsule::RegType::Sz) {
        const std::wstring classes = hive == capsule::HKEY_LOCAL_MACHINE
            ? L"SOFTWARE\\Classes\\" : L"Software\\Classes\\";
        auto key = registry.open_key(hive, classes + path, true);
        ASSERT_TRUE(key.is_ok());
        ASSERT_TRUE(registry.set_value(key.value(), name,
                                       capsule::RegValue{type, value}).is_ok());
        registry.close_key(key.value());
    }

    void url_protocol(const std::wstring& scheme,
                      capsule::RegHandle hive = capsule::HKEY_CURRENT_USER) {
        set(hive, scheme, L"", L"URL:" + scheme);
        set(hive, scheme, L"URL Protocol", L"");
    }

    void command(const std::wstring& cls, const std::wstring& verb, const std::wstring& text,
                 capsule::RegHandle hive = capsule::HKEY_CURRENT_USER,
                 capsule::RegType type = capsule::RegType::Sz) {
        set(hive, cls + L"\\shell\\" + verb + L"\\command", L"", text, type);
    }

    void touch(const std::string& relative) {
        std::ofstream(root / relative).put('x');
    }

    u64 run(const std::string& verb, const std::string& file,
            const std::string& parameters = {}, const std::string& cls = {},
            u32* process = nullptr) {
        launches.clear();
        host_opened.clear();
        set_last_error(0xDEADBEEF);
        return mgr.shell_execute(verb, file, parameters, "", 0, process, cls);
    }
};

const std::wstring kChildQuoted = L"\"C:\\Probe\\shell_assoc_child.exe\"";

} // namespace

TEST_F(ShellAssociationTest, UrlProtocolRunsOpenCommandWithCanonicalUrl) {
    url_protocol(L"vprobe");
    command(L"vprobe", L"open", kChildQuoted + L" \"%1\"");

    // se_url, se_url_open, se_url_upper, see_url.
    EXPECT_EQ(run("", "vprobe://hello/x?y=1"), kOk);
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].path, kChild);
    EXPECT_EQ(launches[0].parameters, "\"vprobe://hello/x?y=1\"");
    EXPECT_TRUE(host_opened.empty());
    EXPECT_EQ(run("OPEN", "VPROBE://Hello/X"), kOk);
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters, "\"vprobe://Hello/X\"");
    EXPECT_EQ(run("open", "vprobe://ex"), kOk);
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters, "\"vprobe://ex/\"");
    // se_url_params: lpParameters is only used through %*.
    EXPECT_EQ(run("", "vprobe://p", "p1 \"p 2\""), kOk);
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters, "\"vprobe://p/\"");
}

TEST_F(ShellAssociationTest, NoCloseProcessReturnsTheHandlerProcess) {
    url_protocol(L"vprobe");
    command(L"vprobe", L"open", kChildQuoted + L" \"%1\"");
    u32 process = 0;
    // see_url_nocp: ok=1 inst=42 hproc=handle.
    EXPECT_EQ(run("", "vprobe://nc", {}, {}, &process), kOk);
    EXPECT_EQ(process, 0x44u);
}

TEST_F(ShellAssociationTest, RegisteredSteamSchemeRunsTheGuestHandler) {
    url_protocol(L"steam", capsule::HKEY_LOCAL_MACHINE);
    command(L"steam", L"open",
            L"\"C:\\Program Files (x86)\\Steam\\steam.exe\" -- \"%1\"",
            capsule::HKEY_LOCAL_MACHINE);
    EXPECT_EQ(run("", "steam://rungameid/123"), kOk);
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].path, "C:\\Program Files (x86)\\Steam\\steam.exe");
    EXPECT_EQ(launches[0].parameters, "-- \"steam://rungameid/123\"");
    EXPECT_TRUE(host_opened.empty());
}

TEST_F(ShellAssociationTest, DefaultVerbIsTheShellDefaultThenOpenThenFirst) {
    url_protocol(L"vprobe2");
    set(capsule::HKEY_CURRENT_USER, L"vprobe2\\shell", L"", L"go");
    command(L"vprobe2", L"go", kChildQuoted + L" go \"%1\"");
    command(L"vprobe2", L"open", kChildQuoted + L" open \"%1\"");
    EXPECT_EQ(run("", "vprobe2://d"), kOk);  // se_defverb_named
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters, "go \"vprobe2://d/\"");
    EXPECT_EQ(run("open", "vprobe2://d"), kOk);  // se_defverb_open_explicit
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters, "open \"vprobe2://d/\"");

    url_protocol(L"vprobe3");
    command(L"vprobe3", L"zzz", kChildQuoted + L" zzz \"%1\"");
    EXPECT_EQ(run("", "vprobe3://z"), kOk);  // se_defverb_first
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters, "zzz \"vprobe3://z/\"");

    // se_doc_default_ghost: a default naming a missing verb does not fall
    // back to open.
    set(capsule::HKEY_CURRENT_USER, L"vprobe2\\shell", L"", L"ghost");
    EXPECT_EQ(run("", "vprobe2://d"), 31u);
    EXPECT_EQ(get_last_error(), kErrorNoAssociation);
    EXPECT_TRUE(launches.empty());
}

TEST_F(ShellAssociationTest, CommandSubstitutesTargetAndParameters) {
    url_protocol(L"vprobe4");
    command(L"vprobe4", L"open",
            kChildQuoted + L" L=%L one=%1 star=%* two=%2 three=%3 pct=%% tilde=%~ x=%9");
    EXPECT_EQ(run("", "vprobe4://s", "a \"b c\" d"), kOk);  // se_subst
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters,
              "L=vprobe4://s/ one=vprobe4://s/ star=a \"b c\" d two=a three=b c "
              "pct=% tilde=%~ x=");
    EXPECT_EQ(run("", "vprobe4://s"), kOk);  // se_subst_noparams
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters,
              "L=vprobe4://s/ one=vprobe4://s/ star= two= three= pct=% tilde=%~ x=");
}

TEST_F(ShellAssociationTest, UnquotedAndArgumentlessCommands) {
    url_protocol(L"vprobe7");
    command(L"vprobe7", L"open", L"C:\\Probe\\shell_assoc_child.exe %1");
    EXPECT_EQ(run("", "vprobe7://u v"), kOk);  // se_unquoted
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].path, kChild);
    EXPECT_EQ(launches[0].parameters, "vprobe7://u v/");
    command(L"vprobe7", L"open", kChildQuoted + L" fixed");
    EXPECT_EQ(run("", "vprobe7://w", "pp"), kOk);  // se_no_pct1_params
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters, "fixed");
}

TEST_F(ShellAssociationTest, ExpandSzCommandIsExpanded) {
    mgr.set_environment_lookup([](std::string_view name) -> std::optional<std::string> {
        if (name == "VPROBE_DIR") return std::string("C:\\Probe");
        return std::nullopt;
    });
    url_protocol(L"vprobe6");
    command(L"vprobe6", L"open", L"\"%VPROBE_DIR%\\shell_assoc_child.exe\" \"%1\"",
            capsule::HKEY_CURRENT_USER, capsule::RegType::ExpandSz);
    EXPECT_EQ(run("", "vprobe6://x"), kOk);  // se_expand_sz
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].path, kChild);
    EXPECT_EQ(launches[0].parameters, "\"vprobe6://x/\"");
}

TEST_F(ShellAssociationTest, UserClassesOverrideMachineClasses) {
    url_protocol(L"vprobeo");
    command(L"vprobeo", L"open", kChildQuoted + L" user \"%1\"");
    command(L"vprobeo", L"open", kChildQuoted + L" machine \"%1\"",
            capsule::HKEY_LOCAL_MACHINE);
    command(L"vprobeo", L"mverb", kChildQuoted + L" mverb \"%1\"",
            capsule::HKEY_LOCAL_MACHINE);
    EXPECT_EQ(run("", "vprobeo://o"), kOk);  // se_hkcu_over_hklm
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters, "user \"vprobeo://o/\"");
    EXPECT_EQ(run("mverb", "vprobeo://o"), kOk);  // se_hklm_verb_merged
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters, "mverb \"vprobeo://o/\"");
}

TEST_F(ShellAssociationTest, MissingAssociationsFailWithTheMeasuredValues) {
    // se_noscheme / see_noscheme_noui: ret 5, last error 0x80004021.
    EXPECT_EQ(run("", "vprobenone://x"), 5u);
    EXPECT_EQ(get_last_error(), kNoClassLastError);
    // se_no_url_protocol: a class without "URL Protocol" is not a protocol.
    set(capsule::HKEY_CURRENT_USER, L"vprobe5", L"", L"URL:VProbe5");
    command(L"vprobe5", L"open", kChildQuoted + L" \"%1\"");
    EXPECT_EQ(run("", "vprobe5://n"), 5u);
    EXPECT_EQ(get_last_error(), kNoClassLastError);
    // se_url_noshell.
    url_protocol(L"vprobe8");
    EXPECT_EQ(run("", "vprobe8://n"), 5u);
    EXPECT_EQ(get_last_error(), kNoClassLastError);
    // se_url_edit / see_url_edit_noui: a verb the class lacks.
    url_protocol(L"vprobe");
    command(L"vprobe", L"open", kChildQuoted + L" \"%1\"");
    EXPECT_EQ(run("edit", "vprobe://e"), 31u);
    EXPECT_EQ(get_last_error(), kErrorNoAssociation);
    // se_canon_leading_ws: not a URL, so a missing file.
    EXPECT_EQ(run("", "  vprobe://h/p"), 2u);
    EXPECT_EQ(get_last_error(), error_codes::ERROR_FILE_NOT_FOUND);
    EXPECT_TRUE(launches.empty());
    EXPECT_TRUE(host_opened.empty());
}

TEST_F(ShellAssociationTest, WebSchemesWithoutAssociationOpenOnTheHost) {
    for (const char* url : {"http://example.com/a", "https://example.com/",
                            "mailto:someone@example.com"}) {
        u32 process = 0x99;
        EXPECT_EQ(run("", url, {}, {}, &process), kOk) << url;
        ASSERT_EQ(host_opened.size(), 1u) << url;
        EXPECT_EQ(host_opened[0], url);
        EXPECT_EQ(process, 0u);
        EXPECT_TRUE(launches.empty());
    }
}

TEST_F(ShellAssociationTest, HostFallbackTrimsOnlyLiteralTrailingUrlWhitespace) {
    struct UrlCase {
        const char* input;
        const char* expected;
    };
    for (const UrlCase& url : {
             UrlCase{"https://host.invalid/path?payload=x ", "https://host.invalid/path?payload=x"},
             UrlCase{"http://host.invalid/path?payload=x\t", "http://host.invalid/path?payload=x"},
             UrlCase{"mailto:synthetic@example.invalid?subject=x\r\n",
                     "mailto:synthetic@example.invalid?subject=x"},
             UrlCase{"https://host.invalid/path?payload=x%20", "https://host.invalid/path?payload=x%20"},
             UrlCase{"https://host.invalid/path?x=A%2fb%26%3d%23+Z&x=%2520&y=&empty#Part%20 ",
                     "https://host.invalid/path?x=A%2fb%26%3d%23+Z&x=%2520&y=&empty#Part%20"},
         }) {
        EXPECT_EQ(run("", url.input), kOk) << url.input;
        ASSERT_EQ(host_opened.size(), 1u) << url.input;
        EXPECT_EQ(host_opened[0], url.expected);
    }
}

TEST_F(ShellAssociationTest, WebSchemeWithAssociationRunsTheGuestHandler) {
    url_protocol(L"https");
    command(L"https", L"open",
            L"\"C:\\Program Files\\Browser\\browser.exe\" --single-argument \"%1\"");
    EXPECT_EQ(run("", "https://example.com/a"), kOk);
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].path, "C:\\Program Files\\Browser\\browser.exe");
    EXPECT_EQ(launches[0].parameters, "--single-argument \"https://example.com/a\"");
    EXPECT_TRUE(host_opened.empty());
}

TEST_F(ShellAssociationTest, DocumentRunsItsProgIdVerb) {
    touch("long dir name/document file.vprobeext");
    set(capsule::HKEY_CURRENT_USER, L".vprobeext", L"", L"VProbe.File");
    command(L"VProbe.File", L"open", kChildQuoted + L" doc \"%1\" %*");
    command(L"VProbe.File", L"lverb", kChildQuoted + L" L \"%L\"");
    command(L"VProbe.File", L"bare", kChildQuoted + L" bare %1");
    const std::string doc = "C:\\long dir name\\document file.vprobeext";
    EXPECT_EQ(run("", doc), kOk);  // se_doc
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].path, kChild);
    EXPECT_EQ(launches[0].parameters, "doc \"" + doc + "\" ");
    EXPECT_EQ(run("", doc, "x \"y z\""), kOk);  // se_doc_params
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters, "doc \"" + doc + "\" x \"y z\"");
    EXPECT_EQ(run("LVERB", doc), kOk);  // se_doc_verb_upper
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters, "L \"" + doc + "\"");
    EXPECT_EQ(run("bare", doc), kOk);  // se_doc_bare
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters, "bare " + doc);
    EXPECT_EQ(run("nosuchverb", doc), 31u);  // se_doc_badverb
    EXPECT_EQ(get_last_error(), kErrorNoAssociation);
}

TEST_F(ShellAssociationTest, DocumentClassSourcesAndFailures) {
    touch("long dir name/orphan.vprobenoext");
    touch("long dir name/d2.vprobeexe2");
    set(capsule::HKEY_CURRENT_USER, L".vprobeext", L"", L"VProbe.File");
    command(L"VProbe.File", L"open", kChildQuoted + L" doc \"%1\" %*");
    const std::string orphan = "C:\\long dir name\\orphan.vprobenoext";

    // see_doc_noassoc_noui: 5 / 0x80004021, and no host fallback.
    EXPECT_EQ(run("", orphan), 5u);
    EXPECT_EQ(get_last_error(), kNoClassLastError);
    EXPECT_TRUE(host_opened.empty());
    // se_doc_missing: 2 / 2 even with a registered extension.
    EXPECT_EQ(run("", "C:\\long dir name\\missing.vprobeext"), 2u);
    EXPECT_EQ(get_last_error(), error_codes::ERROR_FILE_NOT_FOUND);
    // see_class_progid / see_class_ext: lpClass names the class.
    for (const char* cls : {"VProbe.File", ".vprobeext"}) {
        EXPECT_EQ(run("", orphan, {}, cls), kOk) << cls;
        ASSERT_EQ(launches.size(), 1u);
        EXPECT_EQ(launches[0].parameters, "doc \"" + orphan + "\" ");
    }
    // see_ext_key_shell: a ProgID without verbs falls back to the
    // extension key's own shell.
    set(capsule::HKEY_CURRENT_USER, L".vprobeexe2", L"", L"VProbe.Absent");
    command(L".vprobeexe2", L"open", kChildQuoted + L" extkey \"%1\"");
    EXPECT_EQ(run("", "C:\\long dir name\\d2.vprobeexe2"), kOk);
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].parameters, "extkey \"C:\\long dir name\\d2.vprobeexe2\"");
}

TEST(ShellUrlCanonicalTest, MatchesTheMeasuredTargets) {
    // shell_assoc_probe se_canon_* and se_url_*.
    EXPECT_EQ(canonical_shell_url("vprobe://q?x=1"), "vprobe://q/?x=1");
    EXPECT_EQ(canonical_shell_url("vprobe://h#f"), "vprobe://h/#f");
    EXPECT_EQ(canonical_shell_url("vprobe://h:80"), "vprobe://h:80/");
    EXPECT_EQ(canonical_shell_url("vprobe://u@H"), "vprobe://u@H/");
    EXPECT_EQ(canonical_shell_url("vprobe:///abs"), "vprobe:///abs");
    EXPECT_EQ(canonical_shell_url("vprobe://h/a/../b/./c"), "vprobe://h/b/c");
    EXPECT_EQ(canonical_shell_url("vprobe://h/%41%2f"), "vprobe://h/%41%2f");
    EXPECT_EQ(canonical_shell_url("vprobe://h\\p\\q"), "vprobe://h\\p\\q/");
    EXPECT_EQ(canonical_shell_url("vprobe://"), "vprobe:///");
    EXPECT_EQ(canonical_shell_url("vprobe://h/p "), "vprobe://h/p");
    EXPECT_EQ(canonical_shell_url("vprobe://h/\xC3\xA9"), "vprobe://h/\xC3\xA9");
    EXPECT_EQ(canonical_shell_url("vprobe://h/a\"b"), "vprobe://h/a\"b");
    EXPECT_EQ(canonical_shell_url("VPROBE://Hello/X"), "vprobe://Hello/X");
    EXPECT_EQ(canonical_shell_url("vprobe:opaque-part"), "vprobe:opaque-part");
    EXPECT_EQ(canonical_shell_url("vprobe://a b/c"), "vprobe://a b/c");
}

TEST(ShellUrlCanonicalTest, SchemeNeedsTwoCharactersAndALeadingLetter) {
    EXPECT_EQ(shell_url_scheme("C:\\x\\y.txt"), "");
    EXPECT_EQ(shell_url_scheme("  vprobe://h/p"), "");
    EXPECT_EQ(shell_url_scheme("VPROBE://Hello/X"), "vprobe");
    EXPECT_EQ(shell_url_scheme("vprobe:opaque-part"), "vprobe");
    EXPECT_EQ(shell_url_scheme("relative\\path.txt"), "");
}

// The in-box document handlers Vitreo registers (Registry::
// seed_inbox_document_classes): Windows' classes (txtfilelegacy, htmlfile,
// pngfile, InternetShortcut, Applications\notepad.exe) and
// SystemFileAssociations by extension and PerceivedType, naming notepad.exe
// and vitreo_open.exe (dll_registry_host_documents.cpp). The open / print /
// printto commands of txtfilelegacy and Applications\notepad.exe are
// Windows' own (HKCR read on winoracle).
TEST_F(ShellAssociationTest, InboxDocumentsRunTheirHandlers) {
    mgr.set_environment_lookup([](std::string_view name) -> std::optional<std::string> {
        if (name == "SystemRoot") return std::string("C:\\Windows");
        return std::nullopt;
    });
    const std::string notepad = "C:\\Windows\\system32\\NOTEPAD.EXE";
    const std::string open = "C:\\Windows\\System32\\vitreo_open.exe";
    struct Row {
        const char* file;
        const char* verb;
        std::string program;
        std::string parameters;
    };
    const Row rows[] = {
        {"README.txt", "", notepad, "C:\\long dir name\\README.txt"},
        {"README.txt", "print", notepad, "/p C:\\long dir name\\README.txt"},
        {"setup.log", "", notepad, "C:\\long dir name\\setup.log"},       // SystemFileAssociations\.log
        {"app.ini", "", notepad, "C:\\long dir name\\app.ini"},           // PerceivedType text
        {"style.css", "", notepad, "C:\\long dir name\\style.css"},       // CSSfile
        {"ReleaseNotes.html", "", open, "/browser \"C:\\long dir name\\ReleaseNotes.html\""},
        {"page.xml", "", open, "/browser \"C:\\long dir name\\page.xml\""},
        {"ReleaseNotes.html", "print", open, "/print \"C:\\long dir name\\ReleaseNotes.html\""},
        {"logo.png", "", open, "\"C:\\long dir name\\logo.png\""},        // pngfile
        {"photo.heic", "", open, "\"C:\\long dir name\\photo.heic\""},    // PerceivedType image
        {"manual.pdf", "", open, "\"C:\\long dir name\\manual.pdf\""},
        {"Site.url", "", open, "/url \"C:\\long dir name\\Site.url\""},
    };
    for (const Row& r : rows) {
        SCOPED_TRACE(std::string(r.file) + " verb=" + r.verb);
        touch(std::string("long dir name/") + r.file);
        EXPECT_EQ(run(r.verb, std::string("C:\\long dir name\\") + r.file), kOk);
        ASSERT_EQ(launches.size(), 1u);
        EXPECT_EQ(launches[0].path, r.program);
        EXPECT_EQ(launches[0].parameters, r.parameters);
    }
    // An installer's own class for the type wins over the in-box handler.
    set(capsule::HKEY_CURRENT_USER, L".txt", L"", L"VProbe.Text");
    command(L"VProbe.Text", L"open", kChildQuoted + L" mine \"%1\"");
    EXPECT_EQ(run("", "C:\\long dir name\\README.txt"), kOk);
    ASSERT_EQ(launches.size(), 1u);
    EXPECT_EQ(launches[0].path, kChild);
}
