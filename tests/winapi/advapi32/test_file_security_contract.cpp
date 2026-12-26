// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_file_security_contract.cpp
/// @brief The capsule's file and directory security contract (named_sd):
///        default descriptors of new objects, SECURITY_ATTRIBUTES, the
///        propagating aclapi setters, the non-propagating NtSetSecurityObject
///        / SetFileSecurity, the Tree* functions, the aclapi ACL-header
///        reader and the default tree.
///
/// Every expected line is read from the Windows 11 oracle output
/// (tools/oracle_probe/file_security_probe.expected, limited token, x86 and
/// x64 identical; file_security_tree_walk_probe.expected;
/// file_security_acl_header_probe.expected), never from Vitreo. The probe
/// prints the account SIDs as TU (user = TokenOwner) and TG
/// (TokenPrimaryGroup); the test gives the model a principal with distinct
/// SIDs for both so each line compares verbatim. Lines that need the access
/// checks Vitreo does not enforce (sa_dirf, ro_write, deny_*) are not used.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>

#include "capsule/vfs/host_filesystem.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/advapi32/security/file_security.hpp"
#include "winapi/advapi32/security/named_security.hpp"
#include "winapi/advapi32/security/sddl.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr u32 kOGD = named_sd::kOwner | named_sd::kGroup | named_sd::kDacl;
constexpr const char* kUser = "S-1-5-21-111-222-333-1001";
constexpr const char* kGroup = "S-1-5-21-111-222-333-513";
constexpr const char* kLogon = "S-1-5-5-0-4242";

std::string oracle_file(const char* name) {
    return std::string(VITREO_ORACLE_PROBE_DIR) + "/" + name;
}

/// tag -> the rest of its line, from an .expected file.
std::map<std::string, std::string> load_expected(const char* name) {
    std::map<std::string, std::string> out;
    std::ifstream in(oracle_file(name));
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto space = line.find(' ');
        if (space == std::string::npos) continue;
        out.emplace(line.substr(0, space), line.substr(space + 1));
    }
    return out;
}

std::vector<u8> sid_of(const char* text) {
    std::vector<u8> sid;
    EXPECT_EQ(sddl::string_to_sid(text, sid), 0u) << text;
    return sid;
}

std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    for (usize pos = 0; (pos = s.find(from, pos)) != std::string::npos; pos += to.size()) {
        s.replace(pos, from.size(), to);
    }
    return s;
}

class FileSecurityContractTest : public ::testing::Test {
protected:
    capsule::Vfs vfs;
    std::filesystem::path root;
    named_sd::Principal who;
    std::map<std::string, std::string> expected = load_expected("file_security_probe.expected");
    const std::string base = "C:\\Users\\Default\\AppData\\Local\\Temp\\p";

    void SetUp() override {
        ASSERT_FALSE(expected.empty()) << oracle_file("file_security_probe.expected");
        root = std::filesystem::temp_directory_path() /
               ("vitreo-file-security-" + std::to_string(::getpid()));
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root / "Users/Default/AppData/Local/Temp/p");
        ASSERT_TRUE(vfs.mount_drive('C',
            std::make_unique<capsule::HostFileSystem>(root.string())).is_ok());
        // A limited token: owner = user, no owner groups, no privileges,
        // default DACL (A;;GA;;;TU)(A;;GA;;;SY)(A;;GXGR;;;logon)
        // (file_security_probe token_default_dacl).
        who.user = sid_of(kUser);
        who.owner = who.user;
        who.primary_group = sid_of(kGroup);
        who.alias_groups.push_back(sid_of("S-1-5-32-545"));
        who.default_dacl_present = true;
        named_sd::Parts dd = parse(std::string("D:(A;;GA;;;") + kUser + ")(A;;GA;;;SY)(A;;GXGR;;;" +
                                   kLogon + ")");
        who.default_dacl = dd.dacl;
    }
    void TearDown() override { std::filesystem::remove_all(root); }

    std::string p(const std::string& rel) const { return rel.empty() ? base : base + "\\" + rel; }
    void mkfile(const std::string& rel) {
        std::ofstream(root / "Users/Default/AppData/Local/Temp/p" /
                      replace_all(rel, "\\", "/")) << "x";
    }
    void mkdir(const std::string& rel) {
        std::filesystem::create_directories(root / "Users/Default/AppData/Local/Temp/p" /
                                            replace_all(rel, "\\", "/"));
    }

    /// SDDL with TU / TG in place of the test principal's SIDs.
    named_sd::Parts parse(std::string text) {
        text = replace_all(text, ";TU)", std::string(";") + kUser + ")");
        text = replace_all(text, "O:TU", std::string("O:") + kUser);
        text = replace_all(text, "G:TU", std::string("G:") + kUser);
        std::vector<u8> bytes;
        EXPECT_EQ(sddl::string_to_sd(text, bytes), 0u) << text;
        named_sd::Parts parts;
        EXPECT_TRUE(named_sd::parse_sd(bytes, parts)) << text;
        return parts;
    }

    /// What the probe prints for an object: "ctl=XXXX <sddl>".
    std::string render(const named_sd::Parts& parts, u32 si = kOGD) {
        std::vector<u8> bytes = named_sd::build_sd(parts, si);
        sddl::SdView view;
        view.control = static_cast<u16>(bytes[2] | (bytes[3] << 8));
        view.owner = parts.owner;
        view.group = parts.group;
        if (!(si & named_sd::kOwner)) view.owner.clear();
        if (!(si & named_sd::kGroup)) view.group.clear();
        view.dacl_present = (si & named_sd::kDacl) && parts.dacl_present;
        view.dacl_null = parts.dacl_null;
        if (view.dacl_present && !parts.dacl_null) {
            view.dacl = named_sd::build_acl(parts.dacl_revision, parts.dacl);
        }
        std::string text;
        EXPECT_EQ(sddl::sd_to_string(view, si, text), 0u);
        text = replace_all(text, kUser, "TU");
        text = replace_all(text, kGroup, "TG");
        char ctl[16];
        std::snprintf(ctl, sizeof ctl, "%x", view.control);
        return std::string("ctl=") + ctl + " " + text;
    }

    std::string show(const std::string& rel, u32 si = kOGD) {
        named_sd::Parts parts;
        const u32 e = named_sd::effective_file_sd(vfs, p(rel), who, parts);
        if (e != 0) return "ret=" + std::to_string(e);
        return "ret=0 " + render(parts, si);
    }

    /// The probe line for `tag` with the logon SID normalised.
    std::string want(const std::string& tag) {
        auto it = expected.find(tag);
        EXPECT_NE(it, expected.end()) << tag;
        if (it == expected.end()) return {};
        return std::regex_replace(it->second, std::regex("S-1-5-5-0-[0-9]+"), kLogon);
    }

    void set_named(const std::string& rel, u32 info, const std::string& dacl_sddl) {
        named_sd::Parts in = parse(dacl_sddl);
        ASSERT_EQ(named_sd::set_file_sd(vfs, p(rel), info, in, who), 0u) << rel;
    }

    void build_base() {
        set_named("", named_sd::kDacl | named_sd::kProtectedDacl,
                  "D:(A;OICI;FA;;;SY)(A;OICIIO;GA;;;CO)(A;OICIIO;GR;;;CG)(A;CIIO;GR;;;BU)"
                  "(A;OI;GX;;;WD)(A;OICINP;0x1200a9;;;AU)(A;;FA;;;TU)(D;OICIIO;WD;;;S-1-5-7)"
                  "(A;OICI;FA;;;BA)");
    }
};

TEST_F(FileSecurityContractTest, ProfileTempInheritsTheProfileRoot) {
    EXPECT_EQ(show(""), want("base_fresh"));
}

TEST_F(FileSecurityContractTest, NewObjectsInheritByTheMeasuredRules) {
    build_base();
    EXPECT_EQ(show(""), want("base"));   // generic OI ACE split, deny kept in place
    mkfile("f");
    mkdir("d");
    mkfile("d\\f");
    mkdir("d\\d");
    mkfile("d\\d\\f");
    EXPECT_EQ(show("f"), want("f"));
    EXPECT_EQ(show("d"), want("d"));
    EXPECT_EQ(show("d\\f"), want("df"));
    EXPECT_EQ(show("d\\d"), want("dd"));
    EXPECT_EQ(show("d\\d\\f"), want("ddf"));
}

TEST_F(FileSecurityContractTest, SecurityAttributesOnCreate) {
    build_base();
    auto create = [&](const std::string& rel, bool dir, const std::string& sddl) {
        if (dir) mkdir(rel);
        else mkfile(rel);
        const named_sd::Parts in = parse(sddl);
        return named_sd::assign_new_file_sd(vfs, p(rel), dir, &in, who);
    };
    EXPECT_EQ(create("sa_dacl", false, "D:(A;;FA;;;BU)"), 0u);
    EXPECT_EQ(show("sa_dacl"), want("sa_dacl"));
    EXPECT_EQ(create("sa_pdacl", false, "D:P(A;;FA;;;BU)"), 0u);
    EXPECT_EQ(show("sa_pdacl"), want("sa_pdacl"));
    EXPECT_EQ(create("sa_aidacl", false, "D:AI(A;;FA;;;BU)"), 0u);
    EXPECT_EQ(show("sa_aidacl"), want("sa_aidacl"));
    EXPECT_EQ(create("sa_null", false, "D:NO_ACCESS_CONTROL"), 0u);
    EXPECT_EQ(show("sa_null"), want("sa_null"));
    EXPECT_EQ(create("sa_empty", false, "D:"), 0u);
    EXPECT_EQ(show("sa_empty"), want("sa_empty"));
    EXPECT_EQ(create("sa_gwd", false, "G:WD"), 0u);
    EXPECT_EQ(show("sa_gwd"), want("sa_gwd"));
    EXPECT_EQ(create("sa_gen", false, "D:(A;;GA;;;BU)(A;;GR;;;WD)"), 0u);
    EXPECT_EQ(show("sa_gen"), want("sa_gen"));
    EXPECT_EQ(create("sa_dir", true, "D:(A;OICI;FR;;;BU)(A;OICIIO;GA;;;CO)"), 0u);
    EXPECT_EQ(show("sa_dir"), want("sa_dir"));
    EXPECT_EQ(create("sa_pdir", true, "D:P(A;OICI;FA;;;TU)"), 0u);
    mkfile("sa_pdir\\f");
    EXPECT_EQ(show("sa_pdir"), want("sa_pdir"));
    EXPECT_EQ(show("sa_pdir\\f"), want("sa_pdirf"));
    // Nothing inheritable: the token's default DACL, generic rights mapped.
    EXPECT_EQ(create("noinh", true, "D:P(A;;FA;;;TU)(A;;FA;;;SY)"), 0u);
    mkfile("noinh\\f");
    mkdir("noinh\\d");
    EXPECT_EQ(show("noinh"), want("noinh"));
    EXPECT_EQ(show("noinh\\f"), want("noinhf"));
    EXPECT_EQ(show("noinh\\d"), want("noinhd"));
    // A limited token may not make BA or SY the owner (mk_sa_owner_*: 0x51b).
    EXPECT_EQ(named_sd::check_new_file_sd(parse("O:BA"), who), 1307u);
    EXPECT_EQ(named_sd::check_new_file_sd(parse("O:SY"), who), 1307u);
}

TEST_F(FileSecurityContractTest, NtSetSecurityObjectStoresProtectedAndDoesNotPropagate) {
    build_base();
    mkdir("d");
    mkfile("d\\f");
    auto nt_set = [&](const std::string& rel, u32 info, const std::string& sddl) {
        return named_sd::set_object_file_sd(vfs, p(rel), info, parse(sddl), who);
    };
    EXPECT_EQ(nt_set("d", named_sd::kDacl, "D:(A;OICI;FA;;;BU)"), 0u);
    EXPECT_EQ(show("d"), want("sfs_d_d"));
    EXPECT_EQ(show("d\\f"), want("sfs_d_df"));   // keeps what it inherited before
    EXPECT_EQ(nt_set("d\\f", named_sd::kDacl, "D:AI(A;;FR;;;WD)"), 0u);
    EXPECT_EQ(show("d\\f"), want("sfs_df_ai_r"));
    EXPECT_EQ(nt_set("d\\f", named_sd::kDacl, "D:AR(A;;FR;;;WD)"), 0u);
    EXPECT_EQ(show("d\\f"), want("sfs_df_ar_r"));
    EXPECT_EQ(nt_set("d\\f", named_sd::kDacl | named_sd::kUnprotectedDacl, "D:(A;;FR;;;WD)"), 0u);
    EXPECT_EQ(show("d\\f"), want("sfs_df_unprot_r"));
    // Owners a limited token may not assign (sfs_owner_*, nts_owner_*).
    mkfile("f");
    EXPECT_EQ(nt_set("f", named_sd::kOwner, "O:SY"), 1307u);
    EXPECT_EQ(nt_set("f", named_sd::kOwner, "O:BA"), 1307u);
    EXPECT_EQ(show("f"), want("sfs_owner_r"));

    // The propagating aclapi setter afterwards (named_d*): the directory is
    // unprotected again, a protected child only gains SE_DACL_AUTO_INHERITED.
    mkdir("d\\d");
    mkfile("d\\d\\f");
    set_named("d", named_sd::kDacl, "D:(A;OICI;FA;;;BU)");
    EXPECT_EQ(show("d"), want("named_d_d"));
    EXPECT_EQ(show("d\\f"), want("named_d_df"));
    EXPECT_EQ(show("d\\d"), want("named_d_dd"));
    EXPECT_EQ(show("d\\d\\f"), want("named_d_ddf"));
}

TEST_F(FileSecurityContractTest, BurnResetPathPermissionsZeroAcl) {
    build_base();
    mkfile("f");
    // The all-zero ACL WiX Burn passes per-user is read as an empty one
    // (file_security_acl_header_probe zero_unprot) and the file inherits.
    GuestMemory memory;
    constexpr GuestAddr kAcl = 0x100000;
    ASSERT_TRUE(memory.map_region(kAcl, 0x1000, MemoryProtection::ReadWrite).is_ok());
    Marshaler m(memory);
    named_sd::Parts in;
    ASSERT_EQ(file_security::read_aclapi_acl(m, kAcl, in.dacl_revision, in.dacl), 0u);
    EXPECT_TRUE(in.dacl.empty());
    ASSERT_EQ(named_sd::set_file_sd(vfs, p("f"), named_sd::kDacl | named_sd::kUnprotectedDacl,
                                    in, who), 0u);
    EXPECT_EQ(show("f"), want("burn_reset_f"));
}

TEST_F(FileSecurityContractTest, AclapiReadsTheAclHeaderLoosely) {
    GuestMemory memory;
    constexpr GuestAddr kAcl = 0x100000;
    ASSERT_TRUE(memory.map_region(kAcl, 0x1000, MemoryProtection::ReadWrite).is_ok());
    Marshaler m(memory);
    std::vector<std::vector<u8>> aces;
    u8 rev = 0;
    // rev0..rev7: 0..4 accepted, 5..7 ERROR_INVALID_ACL (ret=538 hex).
    for (u8 r = 0; r < 8; ++r) {
        (void)memory.write_u8(kAcl, r);
        (void)memory.write_u16(kAcl + 2, 8);
        (void)memory.write_u16(kAcl + 4, 0);
        EXPECT_EQ(file_security::read_aclapi_acl(m, kAcl, rev, aces), r <= 4 ? 0u : 1336u) << int(r);
    }
    // count2_one: AceCount 2, one real ACE then zeros -> one ACE.
    const u8 ace[20] = {0, 0, 20, 0, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0};
    (void)memory.write_u8(kAcl, 2);
    (void)memory.write_u16(kAcl + 2, 28);
    (void)memory.write_u16(kAcl + 4, 2);
    (void)memory.write_bytes(kAcl + 8, ace, sizeof ace);
    ASSERT_EQ(file_security::read_aclapi_acl(m, kAcl, rev, aces), 0u);
    EXPECT_EQ(aces.size(), 1u);
    // cut_ace: AclSize shorter than the ACE is ignored.
    (void)memory.write_u16(kAcl + 2, 20);
    (void)memory.write_u16(kAcl + 4, 1);
    ASSERT_EQ(file_security::read_aclapi_acl(m, kAcl, rev, aces), 0u);
    EXPECT_EQ(aces.size(), 1u);
}

TEST_F(FileSecurityContractTest, TreeResetAndTreeSet) {
    build_base();
    mkdir("t");
    mkdir("t\\a");
    mkfile("t\\a\\f");
    mkfile("t\\f");
    set_named("t\\a\\f", named_sd::kDacl, "D:(A;;FR;;;WD)");
    set_named("t\\a", named_sd::kDacl | named_sd::kProtectedDacl, "D:(A;OICI;FA;;;TU)");
    struct Event { std::string name; u32 status; bool set; };
    std::vector<Event> events;
    auto cb = [](void* ctx, const std::string& name, u32 status, u32 invoke, bool set) -> u32 {
        static_cast<std::vector<Event>*>(ctx)->push_back({name, status, set});
        return invoke;
    };
    const named_sd::Parts bu = parse("D:(A;OICI;FA;;;BU)");
    ASSERT_EQ(named_sd::tree_apply_file_sd(vfs, p("t"), named_sd::kDacl, bu, true, who, 2, cb,
                                           &events), 0u);
    EXPECT_EQ(show("t"), want("tr_keep_t"));
    EXPECT_EQ(show("t\\a"), want("tr_keep_a"));
    EXPECT_EQ(show("t\\a\\f"), want("tr_keep_af"));
    EXPECT_EQ(show("t\\f"), want("tr_keep_f"));
    // Callback order (tree_reset_keep): a\f post, a post, f pre, f post, t post.
    ASSERT_EQ(events.size(), 5u);
    const std::string t = p("t");
    EXPECT_EQ(events[0].name, t + "\\a\\f"); EXPECT_TRUE(events[0].set);
    EXPECT_EQ(events[1].name, t + "\\a");    EXPECT_TRUE(events[1].set);
    EXPECT_EQ(events[2].name, t + "\\f");    EXPECT_FALSE(events[2].set);
    EXPECT_EQ(events[3].name, t + "\\f");    EXPECT_TRUE(events[3].set);
    EXPECT_EQ(events[4].name, t);            EXPECT_TRUE(events[4].set);

    ASSERT_EQ(named_sd::tree_apply_file_sd(vfs, p("t"), named_sd::kDacl, bu, false, who, 1,
                                           nullptr, nullptr), 0u);
    EXPECT_EQ(show("t\\a"), want("tr_a"));
    EXPECT_EQ(show("t\\a\\f"), want("tr_af"));
    EXPECT_EQ(show("t\\f"), want("tr_f"));
    // A NULL DACL is ERROR_INVALID_ACL (file_security_tree_action_probe
    // reset_null); ProgressCancelOperation up front is ERROR_ACCESS_DENIED
    // (file_security_tree_walk_probe inv=4).
    named_sd::Parts null_dacl;
    null_dacl.dacl_present = true;
    null_dacl.dacl_null = true;
    EXPECT_EQ(named_sd::tree_apply_file_sd(vfs, p("t"), named_sd::kDacl, null_dacl, false, who, 1,
                                           nullptr, nullptr), 1336u);
    EXPECT_EQ(named_sd::tree_apply_file_sd(vfs, p("t"), named_sd::kDacl, bu, false, who, 4, cb,
                                           &events), 5u);
}

TEST_F(FileSecurityContractTest, MovedObjectsKeepWhatTheyInherited) {
    build_base();
    mkdir("d");
    mkfile("d\\mv");
    set_named("d", named_sd::kDacl, "D:(A;OICI;FA;;;BU)");
    const named_sd::Parts pdir = parse("D:P(A;OICI;FA;;;TU)");
    mkdir("sa_pdir");
    ASSERT_EQ(named_sd::assign_new_file_sd(vfs, p("sa_pdir"), true, &pdir, who), 0u);
    named_sd::materialize_file_sd(vfs, p("d\\mv"), who);
    ASSERT_TRUE(vfs.rename(p("d\\mv"), p("sa_pdir\\mv")).is_ok());
    EXPECT_EQ(show("sa_pdir\\mv"), want("moved"));
}

TEST_F(FileSecurityContractTest, DefaultTreeMatchesWindowsWithoutCapabilityAces) {
    // Windows' lines with the capability-specific (S-1-15-3-...) ACEs
    // removed: the capsule has no in-box packaged apps.
    auto strip = [](std::string s) {
        return std::regex_replace(s, std::regex("\\(A;;0x[0-9a-f]+;;;S-1-15-3-[0-9-]+\\)"), "");
    };
    std::ifstream in(oracle_file("file_security_probe.expected"));
    std::string line;
    int checked = 0;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("tree C:\\", 0) != 0) continue;
        const auto ret = line.find(" ret=0 ");
        if (ret == std::string::npos) continue;
        const std::string path = line.substr(5, ret - 5);
        // The capsule's profile is C:\Users\Default (its own rule), and the
        // Public\Desktop / Public\Documents descriptors Windows' setup wrote
        // for named accounts are not synthesized.
        if (path == "C:\\Users\\Default" || path.rfind("C:\\Users\\Public\\", 0) == 0) continue;
        named_sd::Parts parts;
        ASSERT_TRUE(named_sd::default_tree_sd(path, who, parts)) << path;
        EXPECT_EQ("ret=0 " + render(parts), strip(line.substr(ret + 1))) << path;
        ++checked;
    }
    EXPECT_GE(checked, 10);
    named_sd::Parts profile;
    ASSERT_TRUE(named_sd::default_tree_sd("C:\\Users\\Default", who, profile));
    EXPECT_EQ("ret=0 " + render(profile), strip(want("tree_profile")));
}

}  // namespace
