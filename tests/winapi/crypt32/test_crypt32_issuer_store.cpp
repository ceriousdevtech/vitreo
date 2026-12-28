// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_crypt32_issuer_store.cpp
/// @brief CertGetIssuerCertificateFromStore looks in the store it is given and
///        nowhere else: the "issuer" rows of tools/oracle_probe/
///        cert_system_store_probe.c (tests/oracle_data/
///        cert_system_store_probe.expected). What it and
///        CertVerifySubjectCertificateContext report in *pdwFlags:
///        cert_issuer_flags_probe.

#include "../../oracle_data/cert_issuer_flags_certs.h"
#include "../../oracle_data/crypt_chain_certs.h"
#include "crypt32_api_harness.hpp"

#include <filesystem>
#include <map>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::test;

namespace {

class IssuerStore : public testing::TestWithParam<bool> {
protected:
    CryptApi api{GetParam()};

    u64 memory_store() { return api.call("CertOpenStore", {2, 0, 0, 0, 0}); }
    GuestAddr add(u64 store, std::span<const u8> der, bool want = false) {
        const GuestAddr out = api.alloc(8);
        EXPECT_EQ(api.call("CertAddEncodedCertificateToStore",
                           {store, 1, api.put(der.data(), der.size()), der.size(), 4, want ? out : 0}), 1u);
        return want ? static_cast<GuestAddr>(api.ptr_at(out)) : 0;
    }
    void check(const std::string& name, u64 store, GuestAddr subject) {
        static const auto expected = [] {
            std::map<std::string, std::string> rows;
            std::ifstream in(std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "oracle_data" /
                             "cert_system_store_probe.expected");
            for (std::string line; std::getline(in, line);) {
                if (line.rfind("issuer\t", 0) != 0) continue;
                const usize at = line.find('\t', 7);
                rows[line.substr(7, at - 7)] = line.substr(at + 1);
            }
            return rows;
        }();
        ASSERT_TRUE(expected.contains(name));
        const GuestAddr flags = api.alloc(4);
        api.write_u32(flags, 0);
        set_last_error(0xdead);
        const u64 found = api.call("CertGetIssuerCertificateFromStore", {store, subject, 0, flags});
        EXPECT_EQ(std::string(found ? "1" : "0") + "\t" + hex(found ? 0 : get_last_error()) + "\t" + hex(api.u32_at(flags)),
                  expected.at(name)) << name;
        if (found != 0) api.call("CertFreeCertificateContext", {found});
    }
};

TEST_P(IssuerStore, OnlyTheGivenStoreIsSearched) {
    const u64 full = memory_store(), empty = memory_store(), other = memory_store();
    const u64 group = api.call("CertOpenStore", {11, 0, 0, 0, 0});
    const GuestAddr leaf = add(full, kProbeLeafDer, true), middle = add(full, kProbeIntermediateDer, true);
    add(full, kProbeRootDer);
    add(other, kProbeEcDer);
    const auto unattached = static_cast<GuestAddr>(api.call(
        "CertCreateCertificateContext", {1, api.put(kProbeLeafDer, sizeof(kProbeLeafDer)), sizeof(kProbeLeafDer)}));

    check("own_store", full, leaf);
    check("empty_store", empty, leaf);
    check("other_store", other, leaf);
    check("empty_collection", group, leaf);
    check("free_leaf_empty", empty, unattached);
    check("free_leaf_full", full, unattached);
    check("middle_empty", empty, middle);
    ASSERT_EQ(api.call("CertAddStoreToCollection", {group, full, 0, 0}), 1u);
    check("collection", group, leaf);
    // A system store of the current user that holds nothing: no issuer is found
    // there, as in an empty memory store.
    const u64 user = api.call("CertOpenStore", {10, 0, 0, 0x10000, api.put_wstring(u"ProbeEmptyStore")});
    ASSERT_NE(user, 0u);
    check("new_user_store", user, leaf);
    ASSERT_EQ(api.call("CertCloseStore", {full, 0}), 1u);
    check("own_store_closed", full, leaf);
}

/// Every row of cert_issuer_flags_probe.expected.
TEST_P(IssuerStore, ChecksAreReportedInTheFlags) {
    const std::vector<std::pair<std::string, std::span<const u8>>> certs = {
        {"kGoodRoot", kGoodRoot}, {"kOldRoot", kOldRoot}, {"kFutureRoot", kFutureRoot},
        {"kOldLeaf", kOldLeaf}, {"kFutureLeaf", kFutureLeaf}, {"kLeafOfOldRoot", kLeafOfOldRoot},
        {"kPlainLeaf", kPlainLeaf}, {"kTwin", kTwin}, {"kBadRoot", kBadRoot}};
    std::map<std::string, GuestAddr> contexts{{"null", 0}};
    for (const auto& [name, der] : certs) {
        contexts[name] = static_cast<GuestAddr>(
            api.call("CertCreateCertificateContext", {1, api.put(der.data(), der.size()), der.size()}));
        ASSERT_NE(contexts[name], 0u) << name;
    }
    const auto name_of = [&](u64 context) -> std::string {
        if (context == 0) return "none";
        const auto bytes = api.bytes_at(static_cast<GuestAddr>(api.ptr_at(context + (GetParam() ? 8 : 4))),
                                        api.u32_at(context + (GetParam() ? 16 : 8)));
        for (const auto& [name, der] : certs) if (std::ranges::equal(bytes, der)) return name;
        return "unknown";
    };
    // The roots; the roots after the twin; nothing.
    std::array<u64, 3> stores{memory_store(), memory_store(), memory_store()};
    add(stores[1], kTwin);
    for (usize s = 0; s < 2; ++s) for (usize i = 0; i < 3; ++i) add(stores[s], certs[i].second);

    std::ifstream in(std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "oracle_data" /
                     "cert_issuer_flags_probe.expected");
    const GuestAddr flags = api.alloc(4);
    usize rows = 0;
    for (std::string line; std::getline(in, line); ++rows) {
        std::vector<std::string> cell;
        std::istringstream cells(line);
        for (std::string text; std::getline(cells, text, '\t');) cell.push_back(text);
        ASSERT_EQ(cell.size(), 7u) << line;
        const bool verify = cell[0] == "verify";
        api.write_u32(flags, static_cast<u32>(std::stoul(cell[3], nullptr, 16)));
        set_last_error(0xdead);
        const u64 result = verify
            ? api.call("CertVerifySubjectCertificateContext", {contexts.at(cell[1]), contexts.at(cell[2]), flags})
            : api.call("CertGetIssuerCertificateFromStore",
                       {stores[std::stoul(cell[1])], contexts.at(cell[2]), 0, flags});
        const u32 error = result != 0 ? 0 : get_last_error();
        EXPECT_EQ((verify ? std::to_string(result) : name_of(result)) + " " + hex(api.u32_at(flags)) + " " + hex(error),
                  cell[4] + " " + cell[5] + " " + cell[6]) << line;
        if (!verify && result != 0) api.call("CertFreeCertificateContext", {result});
    }
    EXPECT_EQ(rows, 1989u);
}

INSTANTIATE_TEST_SUITE_P(Bitness, IssuerStore, testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace
