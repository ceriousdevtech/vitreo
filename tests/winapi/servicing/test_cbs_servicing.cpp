// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_cbs_servicing.cpp
/// @brief Component-based servicing: manifest grammar, variables, value
///        forms, applicability, closure, placement; and Microsoft's
///        KB4486153 package against a stock Windows' tree and registry
///        (tests/oracle_data/netfx48_winoracle.expected).

#include <gtest/gtest.h>

#include "capsule/registry/registry.hpp"
#include "capsule/vfs/host_filesystem.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/compression/cabinet.hpp"
#include "vitreo/case_fold.hpp"
#include "winapi/system/ntdll/loader/inbox_netfx.hpp"
#include "winapi/system/servicing/cbs_install.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

using namespace vitreo;
using namespace vitreo::winapi::servicing;
namespace fs = std::filesystem;

namespace {

std::span<const u8> bytes_of(const std::string& s) {
    return {reinterpret_cast<const u8*>(s.data()), s.size()};
}
std::span<const u8> bytes_of(const char* s) {
    return {reinterpret_cast<const u8*>(s), std::strlen(s)};
}

std::wstring w(std::string_view s) { return std::wstring(s.begin(), s.end()); }

const char* kComponent = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v3" manifestVersion="1.0">
  <assemblyIdentity name="Sample" version="4.0.1.2" processorArchitecture="msil" language="neutral" buildType="release" publicKeyToken="31BF3856AD364E35" />
  <dependency discoverable="no" resourceType="Resources">
    <dependentAssembly dependencyType="prerequisite">
      <assemblyIdentity name="Sample.Resources" version="4.0.1.2" processorArchitecture="msil" language="*" publicKeyToken="31bf3856ad364e35" />
    </dependentAssembly>
  </dependency>
  <file name="Sample.dll" destinationPath="$(runtime.windows)\Microsoft.NET\Framework\v4.0.30319\" sourceName="Sample.dll" importPath="$(build.nttree)\x\">
    <securityDescriptor name="WRP_FILE_DEFAULT_SDDL" />
    <ngen xmlns="urn:schemas-microsoft-com:asm.v3" managedversion="4.0.0.0" parameter="/queue:1" />
    <gac xmlns="urn:schemas-microsoft-com:asm.v3" clrversion="4.0" managedversion="4.0.0.0" />
    <asmv2:hash xmlns:asmv2="urn:schemas-microsoft-com:asm.v2"><dsig:DigestValue xmlns:dsig="http://www.w3.org/2000/09/xmldsig#">x=</dsig:DigestValue></asmv2:hash>
  </file>
  <file name="data.nlp" sourceName="data.nlp" importPath="$(build.nttree)\x\" />
  <registryKeys>
    <registryKey keyName="HKEY_CLASSES_ROOT\CLSID\{11111111-2222-3333-4444-555555555555}" perUserVirtualization="Disable">
      <registryValue name="" valueType="REG_SZ" value="A &amp; B" />
      <securityDescriptor name="WRP_REGKEY_DEFAULT_SDDL" />
    </registryKey>
  </registryKeys>
  <instrumentation />
</assembly>)";

}  // namespace

TEST(CbsServicing, ParsesComponentManifest) {
    const auto m = parse_component_manifest(bytes_of(kComponent));
    ASSERT_TRUE(m);
    EXPECT_EQ(m->identity.name, "Sample");
    EXPECT_EQ(m->identity.public_key_token, "31bf3856ad364e35");
    EXPECT_FALSE(m->deployment);
    EXPECT_TRUE(m->install_dependencies.empty());   // prerequisite, not install
    ASSERT_EQ(m->files.size(), 2u);
    EXPECT_TRUE(m->files[0].gac);
    EXPECT_TRUE(m->files[0].ngen);
    EXPECT_EQ(m->files[0].gac_version, "4.0.0.0");
    EXPECT_TRUE(m->files[1].destination.empty());
    ASSERT_EQ(m->registry_keys.size(), 1u);
    ASSERT_EQ(m->registry_keys[0].values.size(), 1u);
    EXPECT_EQ(m->registry_keys[0].values[0].value, "A & B");
    const std::set<std::string> unhandled(m->unhandled.begin(), m->unhandled.end());
    EXPECT_TRUE(unhandled.count("file/ngen"));
    EXPECT_TRUE(unhandled.count("instrumentation"));
    EXPECT_TRUE(unhandled.count("registryKey/securityDescriptor"));
    const auto gac = gac_directory(*m, m->files[0]);
    ASSERT_TRUE(gac);
    EXPECT_EQ(*gac, "GAC_MSIL\\Sample\\v4.0_4.0.0.0__31bf3856ad364e35");
}

TEST(CbsServicing, RejectsMalformedXml) {
    EXPECT_FALSE(parse_component_manifest(bytes_of("<assembly><file name=\"a\"></assembly>")));
    EXPECT_FALSE(parse_component_manifest(bytes_of("<assembly><file/></assembly>")));
}

TEST(CbsServicing, ExpandsVariablesPerComponentBitness) {
    Variables native;
    Variables wow;
    wow.wow64_component = true;
    EXPECT_EQ(expand("$(runtime.system32)\\x", native).value(), "C:\\Windows\\System32\\x");
    EXPECT_EQ(expand("$(runtime.system32)\\x", wow).value(), "C:\\Windows\\SysWOW64\\x");
    EXPECT_EQ(expand("$(runtime.wbem)", wow).value(), "C:\\Windows\\SysWOW64\\wbem");
    EXPECT_EQ(expand("$(runtime.programFiles)\\M", wow).value(), "C:\\Program Files (x86)\\M");
    EXPECT_EQ(expand("$(runtime.programFiles)\\M", native).value(), "C:\\Program Files\\M");
    EXPECT_EQ(expand("$(runtime.inf)", native).value(), "C:\\Windows\\INF");
    // "$" + an empty variable leaves an MSBuild property reference.
    EXPECT_EQ(expand("$$(assembly.empty)(Registry:HKLM\\X@Y)", native).value(), "$(Registry:HKLM\\X@Y)");
    std::string unknown;
    EXPECT_FALSE(expand("$(runtime.nope)\\x", native, &unknown));
    EXPECT_EQ(unknown, "runtime.nope");
}

TEST(CbsServicing, RegistryValueForms) {
    using capsule::RegType;
    Variables v;
    std::string why;
    const auto dw = registry_value({"a", "REG_DWORD", "0x00000010", true}, v, why);
    ASSERT_TRUE(dw);
    EXPECT_EQ(std::get<u32>(dw->data), 16u);
    EXPECT_EQ(std::get<u32>(registry_value({"a", "REG_DWORD", "528049", true}, v, why)->data), 528049u);
    EXPECT_FALSE(registry_value({"a", "REG_DWORD", "x", true}, v, why));
    const auto sz = registry_value({"p", "REG_SZ", "$(runtime.windows)\\M\\", true}, v, why);
    EXPECT_EQ(std::get<std::wstring>(sz->data), L"C:\\Windows\\M\\");
    const auto empty = registry_value({".NET4.0C", "REG_SZ", "", false}, v, why);
    ASSERT_TRUE(empty);
    EXPECT_EQ(std::get<std::wstring>(empty->data), L"");
    const auto ex = registry_value({"L", "REG_EXPAND_SZ", "%systemroot%\\a.dll", true}, v, why);
    EXPECT_EQ(ex->type, RegType::ExpandSz);
    EXPECT_EQ(std::get<std::wstring>(ex->data), L"%systemroot%\\a.dll");
    const auto multi = registry_value({"m", "REG_MULTI_SZ", "\"a b\",\"c\"", true}, v, why);
    ASSERT_TRUE(multi);
    EXPECT_EQ(multi->type, RegType::MultiSz);
    EXPECT_EQ(std::get<std::vector<std::wstring>>(multi->data), (std::vector<std::wstring>{L"a b", L"c"}));
    // An empty item is kept byte for byte.
    const auto raw = registry_value({"m", "REG_MULTI_SZ", "\"\",\"x\",\"\"", true}, v, why);
    ASSERT_TRUE(raw);
    EXPECT_EQ(raw->type, RegType::Raw);
    EXPECT_EQ(raw->raw_type, 7u);
    EXPECT_EQ(std::get<std::vector<u8>>(raw->data), (std::vector<u8>{0, 0, 'x', 0, 0, 0, 0, 0, 0, 0}));
    const auto bin = registry_value({"b", "REG_BINARY", "8403FF", true}, v, why);
    EXPECT_EQ(std::get<std::vector<u8>>(bin->data), (std::vector<u8>{0x84, 0x03, 0xFF}));
    EXPECT_FALSE(registry_value({"b", "REG_BINARY", "840", true}, v, why));
    EXPECT_FALSE(registry_value({"b", "REG_RESOURCE_LIST", "00", true}, v, why));
}

TEST(CbsServicing, ParentApplicability) {
    PackageParent p;
    p.build_compare = "GE";
    p.any_of.push_back({"Feature", "10.0.16299.15"});
    PackageParent edition;
    edition.build_compare = "GE";
    edition.any_of.push_back({"Microsoft-Windows-EnterpriseEdition", "10.0.16299.15"});
    p.nested.push_back(edition);
    const OsPackage desktop[] = {{"Feature", "10.0.19041.1"}, {"microsoft-windows-enterpriseedition", "10.0.19041.1"}};
    EXPECT_TRUE(parent_applies(p, desktop));
    const OsPackage no_edition[] = {{"Feature", "10.0.19041.1"}};
    EXPECT_FALSE(parent_applies(p, no_edition));
    const OsPackage old[] = {{"Feature", "10.0.15063.0"}, {"Microsoft-Windows-EnterpriseEdition", "10.0.19041.1"}};
    EXPECT_FALSE(parent_applies(p, old));
}

namespace {

const char* kRootMum = R"(<?xml version="1.0" encoding="utf-8"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v3" manifestVersion="1.0">
  <assemblyIdentity name="Package_for_KB1" version="10.0.1.1" language="neutral" processorArchitecture="amd64" publicKeyToken="31bf3856ad364e35" />
  <package identifier="KB1" releaseType="Update">
    <parent buildCompare="GE" disposition="detect"><assemblyIdentity name="Edition" version="10.0.0.0" processorArchitecture="amd64" language="neutral" /></parent>
    <update name="a"><package integrate="hidden"><assemblyIdentity name="Package_1_for_KB1" version="10.0.1.1" language="neutral" processorArchitecture="amd64" publicKeyToken="31bf3856ad364e35" /></package></update>
    <update name="b"><package integrate="hidden"><assemblyIdentity name="Package_2_for_KB1" version="10.0.1.1" language="neutral" processorArchitecture="amd64" publicKeyToken="31bf3856ad364e35" /></package></update>
  </package>
</assembly>)";

std::string sub_mum(const char* name, const char* parent, const char* deployment) {
    return std::string(R"(<?xml version="1.0"?><assembly xmlns="urn:schemas-microsoft-com:asm.v3"><assemblyIdentity name=")") +
           name + R"(" version="10.0.1.1" language="neutral" processorArchitecture="amd64" publicKeyToken="31bf3856ad364e35" />
<package identifier="KB1"><parent buildCompare="GE"><assemblyIdentity name=")" + parent +
           R"(" version="10.0.0.0" /></parent><update name="u"><applicable disposition="staged"><updateComponent elevate="build"><assemblyIdentity name="x" /></updateComponent></applicable><component><assemblyIdentity name=")" +
           deployment + R"(" version="4.0.1.1" processorArchitecture="amd64" language="neutral" buildType="release" publicKeyToken="b03f5f7f11d50a3a" versionScope="nonSxS" /></component></update></package></assembly>)";
}

const char* kDeployment = R"(<?xml version="1.0" encoding="utf-8"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v3" manifestVersion="1.0">
  <assemblyIdentity name="dep1" version="4.0.1.1" processorArchitecture="amd64" language="neutral" buildType="release" publicKeyToken="b03f5f7f11d50a3a" versionScope="nonSxS" />
  <deployment />
  <dependency discoverable="false"><dependentAssembly dependencyType="install">
    <assemblyIdentity name="NetFx4-Thing" version="4.0.1.1" processorArchitecture="x86" language="neutral" buildType="release" publicKeyToken="b03f5f7f11d50a3a" />
  </dependentAssembly></dependency>
</assembly>)";

const char* kThing = R"(<?xml version="1.0" encoding="utf-8"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v3" manifestVersion="1.0">
  <assemblyIdentity name="NetFx4-Thing" version="4.0.1.1" processorArchitecture="x86" language="neutral" buildType="release" publicKeyToken="b03f5f7f11d50a3a" />
  <file name="thing.dll" destinationPath="$(runtime.system32)\" sourceName="thing.dll" />
  <directories><directory destinationPath="$(runtime.windows)\Microsoft.NET\Framework\v4.0.30319\Config\" /></directories>
  <registryKeys>
    <registryKey keyName="HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\.NETFramework\policy\v4.0"><registryValue name="30319" valueType="REG_SZ" value="30319-30319" /></registryKey>
    <registryKey keyName="HKEY_CLASSES_ROOT\CLSID\{11111111-2222-3333-4444-555555555555}\InprocServer32"><registryValue valueType="REG_SZ" value="$(runtime.system32)\thing.dll" /></registryKey>
  </registryKeys>
</assembly>)";

class Capsule : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = fs::temp_directory_path() / ("vitreo_cbs_" + std::to_string(::getpid()) + "_" +
                                             ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(root_);
        fs::create_directories(root_ / "Windows");
        ASSERT_TRUE(vfs_.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root_.string())).is_ok());
    }
    void TearDown() override { fs::remove_all(root_); }

    std::optional<std::wstring> sz(capsule::RegView view, const std::wstring& key, const std::wstring& name) {
        auto h = registry_.open_key(registry_.view_root(capsule::HKEY_LOCAL_MACHINE, view), key, false, view);
        if (h.is_err()) return std::nullopt;
        auto v = registry_.query_value(h.value(), name);
        registry_.close_key(h.value());
        if (v.is_err() || !std::holds_alternative<std::wstring>(v.value().data)) return std::nullopt;
        return std::get<std::wstring>(v.value().data);
    }

    fs::path root_;
    capsule::Vfs vfs_;
    capsule::Registry registry_;
};

}  // namespace

TEST_F(Capsule, PlansAndAppliesASyntheticPackage) {
    const std::string s1 = sub_mum("Package_1_for_KB1", "Feature", "dep1");
    const std::string s2 = sub_mum("Package_2_for_KB1", "ServerOnly", "dep2");
    const std::string payload = "MZthing";
    PackageFiles files;
    files.emplace("update.mum", bytes_of(kRootMum));
    files.emplace("package_1_for_kb1~31bf3856ad364e35~amd64~~10.0.1.1.mum", bytes_of(s1));
    files.emplace("package_2_for_kb1~31bf3856ad364e35~amd64~~10.0.1.1.mum", bytes_of(s2));
    files.emplace("amd64_dep1_b03f_4.0.1.1_none_1.manifest", bytes_of(kDeployment));
    files.emplace("x86_netfx4-thing_b03f_4.0.1.1_none_2.manifest", bytes_of(kThing));
    files.emplace("x86_netfx4-thing_b03f_4.0.1.1_none_2\\thing.dll", bytes_of(payload));

    std::string why;
    const OsPackage os[] = {{"Edition", "10.0.19041.1"}, {"Feature", "10.0.19041.1"}};
    const auto plan = plan_install(files, os, why);
    ASSERT_TRUE(plan) << why;
    ASSERT_EQ(plan->packages.size(), 1u);   // Package_2's parent is absent
    ASSERT_EQ(plan->components.size(), 2u);

    const OsPackage other_edition[] = {{"Feature", "10.0.19041.1"}};
    EXPECT_FALSE(plan_install(files, other_edition, why));

    InstallReport report;
    ASSERT_TRUE(apply_install(*plan, files, vfs_, registry_, report)) << (report.errors.empty() ? "" : report.errors[0]);
    // Staged in WinSxS, projected for an x86 component into SysWOW64.
    const fs::path staged = root_ / "Windows/WinSxS/x86_netfx4-thing_b03f_4.0.1.1_none_2/thing.dll";
    const fs::path placed = root_ / "Windows/SysWOW64/thing.dll";
    ASSERT_TRUE(fs::exists(staged));
    ASSERT_TRUE(fs::exists(placed));
    struct stat a{}, b{};
    ASSERT_EQ(::stat(staged.c_str(), &a), 0);
    ASSERT_EQ(::stat(placed.c_str(), &b), 0);
    EXPECT_EQ(a.st_ino, b.st_ino);
    EXPECT_TRUE(fs::exists(root_ / "Windows/WinSxS/Manifests/x86_netfx4-thing_b03f_4.0.1.1_none_2.manifest"));
    EXPECT_TRUE(fs::is_directory(root_ / "Windows/Microsoft.NET/Framework/v4.0.30319/Config"));
    EXPECT_TRUE(fs::exists(root_ / "Windows/servicing/Packages/Package_for_KB1~31bf3856ad364e35~amd64~~10.0.1.1.mum"));
    EXPECT_TRUE(fs::exists(root_ / "Windows/servicing/Packages/Package_1_for_KB1~31bf3856ad364e35~amd64~~10.0.1.1.mum"));
    EXPECT_FALSE(fs::exists(root_ / "Windows/servicing/Packages/Package_2_for_KB1~31bf3856ad364e35~amd64~~10.0.1.1.mum"));
    // An x86 component writes the 32-bit registry view.
    EXPECT_EQ(sz(capsule::RegView::Wow32, L"SOFTWARE\\Microsoft\\.NETFramework\\policy\\v4.0", L"30319"),
              std::optional<std::wstring>(L"30319-30319"));
    EXPECT_FALSE(sz(capsule::RegView::Native64, L"SOFTWARE\\Microsoft\\.NETFramework\\policy\\v4.0", L"30319"));
    EXPECT_EQ(sz(capsule::RegView::Wow32,
                 L"SOFTWARE\\Classes\\CLSID\\{11111111-2222-3333-4444-555555555555}\\InprocServer32", L""),
              std::optional<std::wstring>(L"C:\\Windows\\SysWOW64\\thing.dll"));
    EXPECT_TRUE(sz(capsule::RegView::Native64,
                   L"SOFTWARE\\Classes\\WOW6432Node\\CLSID\\{11111111-2222-3333-4444-555555555555}\\InprocServer32", L""));
}

TEST_F(Capsule, MissingComponentFailsThePlan) {
    const std::string s1 = sub_mum("Package_1_for_KB1", "Feature", "dep1");
    PackageFiles files;
    files.emplace("update.mum", bytes_of(kRootMum));
    files.emplace("package_1_for_kb1~31bf3856ad364e35~amd64~~10.0.1.1.mum", bytes_of(s1));
    files.emplace("package_2_for_kb1~31bf3856ad364e35~amd64~~10.0.1.1.mum", bytes_of(s1));
    files.emplace("amd64_dep1_b03f_4.0.1.1_none_1.manifest", bytes_of(kDeployment));
    std::string why;
    const OsPackage os[] = {{"Edition", "10.0.19041.1"}, {"Feature", "10.0.19041.1"}};
    EXPECT_FALSE(plan_install(files, os, why));
    EXPECT_NE(why.find("NetFx4-Thing"), std::string::npos);
}

TEST(CbsServicing, NetFxRegistryPaths) {
    using vitreo::winapi::is_netfx_registry_path;
    EXPECT_TRUE(is_netfx_registry_path(L"HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\NET Framework Setup\\NDP\\v4\\Full"));
    EXPECT_TRUE(is_netfx_registry_path(L"HKEY_LOCAL_MACHINE\\SOFTWARE\\WOW6432Node\\Microsoft\\.NETFramework"));
    EXPECT_TRUE(is_netfx_registry_path(L"hkey_local_machine\\software\\microsoft\\.netframework\\policy\\v4.0"));
    EXPECT_FALSE(is_netfx_registry_path(L"HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\.NETFrameworkX"));
    EXPECT_FALSE(is_netfx_registry_path(L"HKEY_CURRENT_USER\\Software\\Microsoft\\.NETFramework"));
}

// ---------------------------------------------------------------------------
// Microsoft's package (opt-in: VITREO_NETFX48_PACKAGE = path of
// x64-Windows10.0-KB4486153-x64.cab out of NDP48-x86-x64-AllOS-ENU.exe).
// ---------------------------------------------------------------------------

TEST_F(Capsule, Kb4486153MatchesStockWindows) {
    const char* path = std::getenv("VITREO_NETFX48_PACKAGE");
    if (path == nullptr) GTEST_SKIP() << "VITREO_NETFX48_PACKAGE is not set";
    std::ifstream in(path, std::ios::binary);
    ASSERT_TRUE(in);
    const std::vector<u8> cab_bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto cab = compression::cabinet::Cabinet::parse(cab_bytes);
    ASSERT_TRUE(cab.is_ok());
    std::vector<std::vector<u8>> folders;
    for (usize i = 0; i < cab.value().folders().size(); ++i) folders.push_back(cab.value().extract_folder(i).value());
    PackageFiles files;
    for (const auto& f : cab.value().files())
        files.emplace(f.name, compression::cabinet::Cabinet::slice_file(f, folders[f.folder_index]).value());

    const OsPackage desktop[] = {
        {"Microsoft-Windows-EnterpriseEdition", "10.0.19041.1"},
        {"Microsoft-Windows-NetFx4-OC-Package", "10.0.19041.1"},
        {"Microsoft-Windows-NetFx4-US-OC-Package", "10.0.19041.1"},
        {"Microsoft-Windows-NetFx-Shared-Misc", "10.0.19041.1"},
        {"Microsoft-Windows-NetFx-Shared-MOF-Client", "10.0.19041.1"},
        {"Microsoft-Windows-NetFx-Shared-Perfcounters-Client", "10.0.19041.1"},
        {"Microsoft-Windows-NetFx-Shared-Perfcounters-Extended", "10.0.19041.1"},
        {"Microsoft-Windows-NetFx-Shared-Typelibs", "10.0.19041.1"},
        {"Microsoft-Windows-Client-Features-Package00111", "10.0.19041.1"},
        {"Microsoft-Windows-Client-Features-WOW64-Package0017", "10.0.19041.1"},
    };
    std::string why;
    const auto plan = plan_install(files, desktop, why);
    ASSERT_TRUE(plan) << why;
    for (const auto& p : plan->packages)
        EXPECT_EQ(p.manifest.identity.name.find("WinPE"), std::string::npos);
    InstallReport report;
    ASSERT_TRUE(apply_install(*plan, files, vfs_, registry_, report))
        << report.errors.size() << " errors, first: " << (report.errors.empty() ? "" : report.errors[0]);

    // The stock tree (Windows 11, so .NET 4.8.1; same file names).
    std::ifstream ex(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/netfx48_winoracle.expected");
    ASSERT_TRUE(ex);
    std::map<std::string, std::set<std::string>> oracle_files;   // tree -> lower-case relative paths
    struct Val { std::string type, data; };
    std::map<std::string, Val> oracle_values;   // "view|key|name" -> value
    std::vector<std::pair<int, std::string>> oracle_keys;
    for (std::string line; std::getline(ex, line);) {
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> f;
        std::stringstream ss(line);
        for (std::string part; std::getline(ss, part, '\t');) f.push_back(part);
        if (line.back() == '\t') f.push_back("");
        if (f[0] == "F") oracle_files[f[1]].insert(ascii_to_lower(f[2]));
        else if (f[0] == "K") oracle_keys.emplace_back(std::stoi(f[1]), f[2]);
        else if (f[0] == "V") oracle_values[f[1] + "|" + f[2] + "|" + f[3]] = {f[4], f.size() > 5 ? f[5] : ""};
    }
    const auto ours = [&](const fs::path& dir) {
        std::set<std::string> out;
        for (const auto& e : fs::recursive_directory_iterator(dir))
            if (e.is_regular_file()) out.insert(ascii_to_lower(fs::relative(e.path(), dir).string()));
        return out;
    };
    const auto windows_style = [](std::set<std::string> s) {
        std::set<std::string> out;
        for (std::string p : s) {
            std::replace(p.begin(), p.end(), '/', '\\');
            out.insert(p);
        }
        return out;
    };
    // Differences that belong to other components: ngen output (not run,
    // recorded gap) and the NgenAssemblyExclusionClient package's list.
    const auto not_ours = [](const std::string& p) {
        return p.rfind("nativeimages\\", 0) == 0 || p == "ngen.log" || p == "ngen.old.log" ||
               p == "clientexclusionlist.xml";
    };
    for (const auto& [tree, dir] : {std::pair{std::string("fw32"), root_ / "Windows/Microsoft.NET/Framework/v4.0.30319"},
                                    std::pair{std::string("fw64"), root_ / "Windows/Microsoft.NET/Framework64/v4.0.30319"}}) {
        const auto have = windows_style(ours(dir));
        for (const std::string& p : oracle_files[tree])
            if (!not_ours(p)) EXPECT_TRUE(have.count(p)) << tree << " lacks " << p;
        for (const std::string& p : have) EXPECT_TRUE(oracle_files[tree].count(p)) << tree << " has extra " << p;
    }
    const auto gac = windows_style(ours(root_ / "Windows/Microsoft.NET/assembly"));
    EXPECT_EQ(gac.size(), 297u);
    for (const std::string& p : gac) EXPECT_TRUE(oracle_files["gac"].count(p)) << "GAC has extra " << p;

    // Registry: every stock key and value, same type; Release / Version are
    // what this package declares (4.8 on Windows 10, not Windows 11's 4.8.1).
    for (const auto& [view, key] : oracle_keys) {
        const capsule::RegView v = view == 64 ? capsule::RegView::Native64 : capsule::RegView::Wow32;
        auto h = registry_.open_key(registry_.view_root(capsule::HKEY_LOCAL_MACHINE, v),
                                    L"SOFTWARE\\Microsoft\\" + w(key), false, v);
        EXPECT_TRUE(h.is_ok()) << view << " " << key;
        if (h.is_ok()) registry_.close_key(h.value());
    }
    for (const auto& [id, val] : oracle_values) {
        const usize a = id.find('|'), b = id.find('|', a + 1);
        const int view = std::stoi(id.substr(0, a));
        const std::string key = id.substr(a + 1, b - a - 1), name = id.substr(b + 1);
        const capsule::RegView v = view == 64 ? capsule::RegView::Native64 : capsule::RegView::Wow32;
        auto h = registry_.open_key(registry_.view_root(capsule::HKEY_LOCAL_MACHINE, v),
                                    L"SOFTWARE\\Microsoft\\" + w(key), false, v);
        ASSERT_TRUE(h.is_ok()) << id;
        const auto q = registry_.query_value(h.value(), w(name));
        registry_.close_key(h.value());
        ASSERT_TRUE(q.is_ok()) << id;
        std::string data;
        if (val.type == "REG_DWORD") {
            ASSERT_TRUE(std::holds_alternative<u32>(q.value().data)) << id;
            data = std::to_string(std::get<u32>(q.value().data));
        } else {
            ASSERT_TRUE(std::holds_alternative<std::wstring>(q.value().data)) << id;
            const auto& ws = std::get<std::wstring>(q.value().data);
            data.assign(ws.begin(), ws.end());
        }
        if (name == "Release") EXPECT_EQ(data, "528049") << id;
        else if (name == "Version") EXPECT_TRUE(data == "4.8.03761" || data == val.data) << id << " = " << data;
        else EXPECT_EQ(data, val.data) << id;
    }
}
