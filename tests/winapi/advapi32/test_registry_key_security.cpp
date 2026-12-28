// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_registry_key_security.cpp
/// @brief Registry key descriptors, inheritance, aclapi propagation and the
///        open/create access check, against Windows 11:
///        tests/oracle_data/reg_default_security_probe.{x64,x86}.expected
///        (tools/oracle_probe/reg_default_security_probe.c, run elevated).

#include <gtest/gtest.h>

#include "capsule/registry/registry.hpp"
#include "winapi/advapi32/registry/registry.hpp"
#include "winapi/advapi32/security/registry_key_security.hpp"
#include "winapi/advapi32/security/sddl.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/common/elevation.hpp"
#include "winapi/system/ntdll/object/handle.hpp"

#include <fstream>
#include <map>
#include <string>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

using KeyPath = capsule::Registry::KeyPath;

std::map<std::string, std::string> load_expected(const std::string& file) {
    std::map<std::string, std::string> out;
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + file);
    std::string line;
    while (std::getline(in, line)) {
        const auto space = line.find(' ');
        if (space == std::string::npos) continue;
        out[line.substr(0, space)] = line.substr(space + 1);
    }
    return out;
}

KeyPath split(const std::wstring& path) {
    KeyPath out;
    std::wstring part;
    for (wchar_t ch : path) {
        if (ch == L'\\') {
            out.push_back(part);
            part.clear();
        } else {
            part.push_back(ch);
        }
    }
    out.push_back(part);
    return out;
}

class RegistryKeySecurityOracle : public ::testing::TestWithParam<const char*> {
protected:
    HandleTable handles;
    capsule::Registry registry;
    RegistryThunks reg{registry, handles};
    GuestElevationState elevated{true};
    SecurityStubs stubs{handles, nullptr, &elevated};
    DllExports exports;
    std::map<std::string, std::string> expected;
    RegistryKeySecurity* model = nullptr;

    void SetUp() override {
        add_registry_key_security_exports(exports, stubs, reg);
        model = stubs.key_security();
        ASSERT_NE(model, nullptr);
        expected = load_expected(GetParam());
        ASSERT_FALSE(expected.empty()) << GetParam();
    }

    /// "ctl=0x.... O:..G:..D:.." as the probe prints it (user SID as USER).
    std::string describe(const KeyPath& path, bool owner_group = true) {
        named_sd::Parts parts;
        if (!model->effective(path, parts)) return "missing";
        sddl::SdView view;
        view.control = static_cast<u16>(0x8004 | parts.control);
        view.owner = parts.owner;
        view.group = parts.group;
        view.dacl_present = true;
        view.dacl_null = parts.dacl_null;
        if (!parts.dacl_null) view.dacl = named_sd::build_acl(parts.dacl_revision, parts.dacl);
        std::string text;
        if (sddl::sd_to_string(view, owner_group ? 7u : 4u, text) != 0) return "unprintable";
        const std::string user = sddl::sid_to_string(stubs.principal().user);
        for (usize at = text.find(user); at != std::string::npos; at = text.find(user, at)) {
            text.replace(at, user.size(), "USER");
        }
        char ctl[32];
        std::snprintf(ctl, sizeof ctl, "ctl=0x%04x ", view.control);
        return ctl + text;
    }
    /// The expected line without its owner and group ("ctl=.. D:..").
    std::string dacl_only(const std::string& tag) {
        const std::string& line = expected.at(tag);
        const auto d = line.find("D:");
        return line.substr(0, line.find(' ') + 1) + line.substr(d);
    }
    KeyPath create(const std::wstring& path, u32 view_flag) {
        const auto parts = split(path);
        u64 root = parts[0] == L"HKEY_LOCAL_MACHINE" ? capsule::HKEY_LOCAL_MACHINE : capsule::HKEY_CURRENT_USER;
        std::wstring rest;
        for (usize i = 1; i < parts.size(); ++i) rest += (i > 1 ? L"\\" : L"") + parts[i];
        u64 key = 0;
        u32 disposition = 0;
        EXPECT_EQ(reg.reg_create_key_ex_w(root, rest, &key, &disposition, 0xF003Fu | view_flag), 0u);
        const auto physical = reg.physical_key_path(key);
        EXPECT_TRUE(physical.has_value());
        return physical.value_or(KeyPath{});
    }
    named_sd::Parts aces(const char* dacl_sddl) {
        std::vector<u8> sd;
        EXPECT_EQ(sddl::string_to_sd(dacl_sddl, sd), 0u) << dacl_sddl;
        named_sd::Parts parts;
        EXPECT_TRUE(named_sd::parse_sd(sd, parts));
        return parts;
    }
};

TEST_P(RegistryKeySecurityOracle, HiveRootsCarryTheirWindowsDescriptors) {
    const std::pair<const char*, const wchar_t*> keys[] = {
        {"hklm", L"HKEY_LOCAL_MACHINE"},
        {"hklm_software", L"HKEY_LOCAL_MACHINE\\SOFTWARE"},
        {"hklm_software_wow32", L"HKEY_LOCAL_MACHINE\\SOFTWARE\\WOW6432Node"},
        {"hklm_software_classes", L"HKEY_LOCAL_MACHINE\\SOFTWARE\\Classes"},
        {"hklm_software_microsoft", L"HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft"},
        {"hklm_software_microsoft_wow32", L"HKEY_LOCAL_MACHINE\\SOFTWARE\\WOW6432Node\\Microsoft"},
        {"hklm_software_cv", L"HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion"},
        {"hklm_software_policies", L"HKEY_LOCAL_MACHINE\\SOFTWARE\\Policies"},
        {"hklm_system", L"HKEY_LOCAL_MACHINE\\SYSTEM"},
        {"hklm_system_ccs", L"HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet"},
        {"hklm_hardware", L"HKEY_LOCAL_MACHINE\\HARDWARE"},
        {"hkcu", L"HKEY_CURRENT_USER"},
        {"hkcu_software", L"HKEY_CURRENT_USER\\Software"},
        {"hkcu_software_classes", L"HKEY_CURRENT_USER\\Software\\Classes"},
        {"hkcu_software_microsoft", L"HKEY_CURRENT_USER\\Software\\Microsoft"},
        {"hkcu_environment", L"HKEY_CURRENT_USER\\Environment"},
        {"hkcu_control_panel", L"HKEY_CURRENT_USER\\Control Panel"},
        {"hku", L"HKEY_USERS"},
        {"hku_default", L"HKEY_USERS\\.DEFAULT"},
    };
    for (const auto& [tag, path] : keys) {
        const KeyPath key = split(path);
        // Make sure the key exists in this fresh capsule.
        u64 root = key[0] == L"HKEY_LOCAL_MACHINE" ? capsule::HKEY_LOCAL_MACHINE
                 : key[0] == L"HKEY_CURRENT_USER"  ? capsule::HKEY_CURRENT_USER
                                                   : capsule::HKEY_USERS;
        std::wstring rest;
        for (usize i = 1; i < key.size(); ++i) rest += (i > 1 ? L"\\" : L"") + key[i];
        if (!rest.empty()) ASSERT_TRUE(registry.open_key(root, rest, true).is_ok()) << tag;
        EXPECT_EQ(describe(key), expected.at(tag)) << tag;
    }
    // HKEY_CLASSES_ROOT itself reports the machine classes key's descriptor.
    const auto hkcr = reg.physical_key_path(capsule::HKEY_CLASSES_ROOT);
    ASSERT_TRUE(hkcr.has_value());
    EXPECT_EQ(describe(*hkcr), expected.at("hkcr"));
}

TEST_P(RegistryKeySecurityOracle, NewKeysInherit) {
    EXPECT_EQ(describe(create(L"HKEY_LOCAL_MACHINE\\Software\\VitreoProbe", 0x100), false), dacl_only("new_hklm"));
    EXPECT_EQ(describe(create(L"HKEY_LOCAL_MACHINE\\Software\\VitreoProbe\\B", 0x100), false),
              dacl_only("new_hklm_child"));
    EXPECT_EQ(describe(create(L"HKEY_LOCAL_MACHINE\\Software\\VitreoProbe\\B\\C", 0x100), false),
              dacl_only("new_hklm_grandchild"));
    EXPECT_EQ(describe(create(L"HKEY_LOCAL_MACHINE\\Software\\VitreoProbe", 0x200), false),
              dacl_only("new_hklm_wow32"));
    EXPECT_EQ(describe(create(L"HKEY_CURRENT_USER\\Software\\VitreoProbe", 0), false), dacl_only("new_hkcu"));
    EXPECT_EQ(describe(create(L"HKEY_CURRENT_USER\\Software\\VitreoProbe\\B", 0), false),
              dacl_only("new_hkcu_child"));
}

TEST_P(RegistryKeySecurityOracle, AclapiPropagatesAndLowLevelDoesNot) {
    const KeyPath a = create(L"HKEY_LOCAL_MACHINE\\Software\\VitreoProbe", 0x100);
    const KeyPath b = create(L"HKEY_LOCAL_MACHINE\\Software\\VitreoProbe\\B", 0x100);
    const KeyPath c = create(L"HKEY_LOCAL_MACHINE\\Software\\VitreoProbe\\B\\C", 0x100);
    constexpr u32 kDacl = 4, kProtected = 0x80000000u, kUnprotected = 0x20000000u;

    // The inherited DACL plus one inherit-only ACE: what a program sets that
    // reads the key's DACL and adds an entry.
    named_sd::Parts in;
    ASSERT_TRUE(model->effective(b, in));
    in.dacl.insert(in.dacl.begin(), aces("D:(A;OICIIO;0x2001f;;;IU)").dacl.front());
    ASSERT_EQ(model->set_aclapi(b, kDacl, in), 0u);
    EXPECT_EQ(describe(b, false), dacl_only("after_aclapi_b"));
    EXPECT_EQ(describe(c, false), dacl_only("after_aclapi_c"));
    EXPECT_EQ(describe(create(L"HKEY_LOCAL_MACHINE\\Software\\VitreoProbe\\B\\D", 0x100), false),
              dacl_only("after_aclapi_new_d"));

    // A DACL holding only the new ACE: inheritance still comes from A.
    ASSERT_EQ(model->set_aclapi(b, kDacl, aces("D:(A;CIIO;KR;;;IU)")), 0u);
    EXPECT_EQ(describe(b, false), dacl_only("after_aclapi_only_b"));
    EXPECT_EQ(describe(c, false), dacl_only("after_aclapi_only_c"));
    u32 granted = 0;
    EXPECT_EQ(model->check_open(b, 0x20019u, granted), 0u);   // open_b_read_after_only

    // Protected: nothing inherited, the owner keeps READ_CONTROL | WRITE_DAC.
    ASSERT_EQ(model->set_aclapi(b, kDacl | kProtected, aces("D:(A;CIIO;KR;;;IU)")), 0u);
    EXPECT_EQ(describe(b, false), dacl_only("after_protected_b"));
    EXPECT_EQ(describe(c, false), dacl_only("after_protected_c"));
    EXPECT_EQ(model->check_open(b, 0x20019u, granted), 5u);       // open_b_read_protected
    EXPECT_EQ(model->check_open(b, 0x00020000u, granted), 0u);    // open_b_rc_protected
    EXPECT_EQ(model->check_open(b, 0x00040000u, granted), 0u);    // open_b_wd_protected
    EXPECT_EQ(model->check_open(b, 0x02000000u, granted), 0u);    // open_b_max_protected
    // open_c_read_protected is 5 in the probe because it ran over ssh: a
    // NETWORK logon, whose token has no INTERACTIVE (S-1-5-4) group. C's only
    // ACE grants KEY_READ to INTERACTIVE, which Vitreo's desktop token holds.
    EXPECT_EQ(model->check_open(c, 0x20019u, granted), 0u);
    {
        u64 e = 0;
        u32 disposition = 0;
        EXPECT_EQ(reg.reg_create_key_ex_w(capsule::HKEY_LOCAL_MACHINE, L"Software\\VitreoProbe\\B\\E", &e,
                                          &disposition, 0x20019u | 0x100u),
                  5u);                                            // create_under_protected_b
    }

    ASSERT_EQ(model->set_aclapi(b, kDacl | kUnprotected, aces("D:(A;CI;KA;;;BA)")), 0u);
    EXPECT_EQ(describe(b, false), dacl_only("after_unprotect_b"));

    // RegSetKeySecurity on A: stored as given, B and C keep theirs.
    named_sd::Parts low;
    ASSERT_TRUE(model->effective(a, low));
    low.dacl.insert(low.dacl.begin(), aces("D:(A;CI;KR;;;LS)").dacl.front());
    low.control = 0;
    ASSERT_EQ(model->store_low_level(a, low), 0u);
    EXPECT_EQ(describe(a, false), dacl_only("after_regset_a"));
    EXPECT_EQ(describe(b, false), dacl_only("after_regset_b"));
    EXPECT_EQ(describe(c, false), dacl_only("after_regset_c"));
    EXPECT_EQ(describe(create(L"HKEY_LOCAL_MACHINE\\Software\\VitreoProbe\\F", 0x100), false),
              dacl_only("after_regset_new_f"));
}

INSTANTIATE_TEST_SUITE_P(Bitness, RegistryKeySecurityOracle,
                         ::testing::Values("reg_default_security_probe.x64.expected",
                                           "reg_default_security_probe.x86.expected"),
                         [](const auto& info) {
                             return std::string(info.param).find("x86") != std::string::npos ? "x86" : "x64";
                         });

}  // namespace
