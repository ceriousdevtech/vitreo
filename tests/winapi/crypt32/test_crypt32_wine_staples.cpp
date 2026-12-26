// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_crypt32_wine_staples.cpp
/// @brief CertCompareCertificate, CertGetSubjectCertificateFromStore,
///        CertFreeCRL/CTLContext, CryptEncodeObject(Ex),
///        CryptImportPublicKeyInfo(Ex2), CryptMsgOpenToDecode / CryptMsgUpdate
///        and the catalog-admin hashes, replayed against Windows.
///
/// Replays tools/oracle_probe/wine_staples_crypt_probe.c at both pointer
/// widths and compares each row with tests/oracle_data/
/// wine_staples_crypt_probe{32,64}.expected (Windows 11). Expected values
/// therefore come from Windows, never from this implementation.

#include "crypt32_api_harness.hpp"

#include <capsule/vfs/host_filesystem.hpp>
#include <capsule/vfs/vfs.hpp>
#include <winapi/advapi32/security/crypto_internal.hpp>
#include <winapi/system/bcrypt/bcrypt.hpp>
#include <winapi/system/crypt32/guest_block.hpp>
#include <winapi/system/ntdll/io/file.hpp>

#include <ctime>
#include <filesystem>
#include <functional>
#include <fstream>
#include <unistd.h>

#include "../../oracle_data/crypt_chain_certs.h"

using namespace vitreo;
using namespace vitreo::winapi;
using vitreo::winapi::test::CryptApi;
using vitreo::winapi::test::bytes_hex;
using vitreo::winapi::test::hex;

namespace {

constexpr u32 X509 = 0x1, PKCS7 = 0x10000, BOTH = X509 | PKCS7;

std::vector<std::string> windows(bool is64) {
    return test::read_expected(std::string("wine_staples_crypt_probe") + (is64 ? "64" : "32") + ".expected");
}

std::string row_of(const std::vector<std::string>& lines, const std::string& key) {
    for (const auto& l : lines) {
        if (l.compare(0, key.size(), key) == 0 && (l.size() == key.size() || l[key.size()] == '\t')) return l;
    }
    return "<no Windows row " + key + ">";
}

std::filesystem::path fixtures() { return std::filesystem::path(__FILE__).parent_path() / "fixtures"; }

std::vector<u8> file_bytes(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

struct Replay {
    explicit Replay(bool is64) : api(is64), want(windows(is64)) {}
    CryptApi api;
    std::vector<std::string> want;
    u32 ps() const { return api.ptr_size(); }
    void check(const std::string& key, const std::string& line) {
        EXPECT_EQ(line, row_of(want, key)) << (api.is64() ? "x64" : "x86");
    }
    std::string head(const std::string& name, u64 ret) {
        return name + "\t" + hex(ret) + "\t" + hex(get_last_error());
    }
    GuestAddr context(const u8* der, usize n) {
        return static_cast<GuestAddr>(api.call("CertCreateCertificateContext", {X509, api.put(der, n), n}));
    }
    GuestAddr info_of(GuestAddr ctx) { return static_cast<GuestAddr>(api.ptr_at(ctx + 3 * ps())); }
};

// ---------------------------------------------------------------- certs
void certs(Replay& r) {
    auto& api = r.api;
    const u32 ps = r.ps();
    const GuestAddr leaf = r.context(kProbeLeafDer, sizeof kProbeLeafDer);
    const GuestAddr leaf2 = r.context(kProbeLeafDer, sizeof kProbeLeafDer);
    const GuestAddr bad = r.context(kProbeBadSignatureLeafDer, sizeof kProbeBadSignatureLeafDer);
    const GuestAddr inter = r.context(kProbeIntermediateDer, sizeof kProbeIntermediateDer);
    const GuestAddr expired = r.context(kProbeExpiredLeafDer, sizeof kProbeExpiredLeafDer);
    struct C { const char* n; u32 enc; GuestAddr a, b; };
    const C cases[] = {
        {"ccc_same", X509, leaf, leaf}, {"ccc_copy", X509, leaf, leaf2}, {"ccc_badsig", X509, leaf, bad},
        {"ccc_inter", X509, leaf, inter}, {"ccc_expired", X509, leaf, expired}, {"ccc_enc0", 0, leaf, leaf2},
        {"ccc_enc_pkcs7", PKCS7, leaf, leaf2}, {"ccc_enc_both", BOTH, leaf, inter},
    };
    for (const auto& c : cases) {
        set_last_error(0xdead);
        const u64 ok = api.call("CertCompareCertificate", {c.enc, r.info_of(c.a), r.info_of(c.b)});
        r.check(c.n, r.head(c.n, ok));
    }
    const crypt32::CertLayout l(api.is64());
    auto info_copy = [&](GuestAddr src) {
        const GuestAddr at = api.alloc(l.info_size, 8);
        const auto bytes = api.bytes_at(src, l.info_size);
        EXPECT_TRUE(api.memory().write_bytes(at, bytes.data(), bytes.size()).is_ok());
        return at;
    };
    const GuestAddr x = info_copy(r.info_of(leaf)), y = info_copy(r.info_of(leaf));
    const u8 s1[1] = {0x01}, s2[2] = {0x01, 0x00}, s3[2] = {0x01, 0xff};
    api.write_u32(x + l.serial, 1); api.write_ptr(x + l.serial + ps, api.put(s1, 1));
    api.write_u32(y + l.serial, 2); api.write_ptr(y + l.serial + ps, api.put(s2, 2));
    set_last_error(0xdead);
    r.check("ccc_serial_highzero", r.head("ccc_serial_highzero", api.call("CertCompareCertificate", {X509, x, y})));
    api.write_ptr(y + l.serial + ps, api.put(s3, 2));
    set_last_error(0xdead);
    r.check("ccc_serial_highff", r.head("ccc_serial_highff", api.call("CertCompareCertificate", {X509, x, y})));

    const u64 store = api.call("CertOpenStore", {2, 0, 0, 0, 0});
    (void)api.call("CertAddEncodedCertificateToStore",
                   {store, X509, api.put(kProbeIntermediateDer, sizeof kProbeIntermediateDer),
                    sizeof kProbeIntermediateDer, 4, 0});
    (void)api.call("CertAddEncodedCertificateToStore",
                   {store, X509, api.put(kProbeLeafDer, sizeof kProbeLeafDer), sizeof kProbeLeafDer, 4, 0});
    const GuestAddr want = api.alloc(l.info_size, 8);
    auto set_want = [&](GuestAddr from) {
        for (u32 i = 0; i < l.blob; i += 4) {
            api.write_u32(want + l.issuer + i, api.u32_at(r.info_of(from) + l.issuer + i));
            api.write_u32(want + l.serial + i, api.u32_at(r.info_of(from) + l.serial + i));
        }
    };
    auto cgs = [&](const char* name, u64 s, u32 enc, std::function<std::string(GuestAddr)> tail) {
        set_last_error(0xdead);
        const GuestAddr got = static_cast<GuestAddr>(api.call("CertGetSubjectCertificateFromStore", {s, enc, want}));
        std::string line = std::string(name) + "\t" + hex(got != 0) + "\t" + hex(get_last_error());
        if (tail) line += tail(got);
        r.check(name, line);
        if (got) (void)api.call("CertFreeCertificateContext", {got});
    };
    set_want(leaf);
    cgs("cgs_found", store, X509, [&](GuestAddr got) {
        if (!got) return std::string("\t");
        return std::string("\t") + (api.u32_at(got + 2 * ps) == sizeof kProbeLeafDer ? "is-leaf" : "other") + "\t" +
               hex(api.ptr_at(got + 4 * ps) == store) + "\t" + hex(api.u32_at(got));
    });
    set_want(inter);
    cgs("cgs_found_inter", store, BOTH, [&](GuestAddr got) {
        if (!got) return std::string("\t");
        return std::string("\t") + (api.u32_at(got + 2 * ps) == sizeof kProbeIntermediateDer ? "is-inter" : "other");
    });
    api.write_u32(want + l.serial, 1);
    api.write_ptr(want + l.serial + ps, api.put(s1, 1));
    cgs("cgs_missing", store, X509, nullptr);
    set_want(leaf);
    cgs("cgs_enc0", store, 0, nullptr);
    cgs("cgs_enc_pkcs7", store, PKCS7, nullptr);
    const u64 empty = api.call("CertOpenStore", {2, 0, 0, 0, 0});
    cgs("cgs_empty", empty, X509, nullptr);
    const u64 coll = api.call("CertOpenStore", {11, 0, 0, 0, 0});
    (void)api.call("CertAddStoreToCollection", {coll, empty, 0, 0});
    (void)api.call("CertAddStoreToCollection", {coll, store, 0, 0});
    cgs("cgs_collection", coll, X509, [&](GuestAddr got) {
        if (!got) return std::string("\t");
        return "\t" + hex(api.ptr_at(got + 4 * ps) == store) + "\t" + hex(api.ptr_at(got + 4 * ps) == coll);
    });
    set_last_error(0xdead);
    r.check("crl_free_null", r.head("crl_free_null", api.call("CertFreeCRLContext", {0})));
    set_last_error(0xdead);
    r.check("ctl_free_null", r.head("ctl_free_null", api.call("CertFreeCTLContext", {0})));
}

// ---------------------------------------------------------------- encode
void encode(Replay& r) {
    auto& api = r.api;
    const u32 ps = r.ps();
    const GuestAddr out = api.alloc(4096, 16), size = api.alloc(4, 4);
    auto enc = [&](const std::string& name, u32 encoding, u64 type, GuestAddr info) {
        api.write_u32(size, 0);
        set_last_error(0xdead);
        const u64 ok = api.call("CryptEncodeObject", {encoding, type, info, 0, size});
        std::string line = "enc_" + name + "\t" + hex(ok) + "\t" + hex(get_last_error()) + "\t" + hex(api.u32_at(size));
        const u32 n = api.u32_at(size);
        if (ok && n) {
            api.write_u32(size, n - 1);
            set_last_error(0xdead);
            const u64 s = api.call("CryptEncodeObject", {encoding, type, info, out, size});
            line += "\t" + hex(s) + "\t" + hex(get_last_error()) + "\t" + hex(api.u32_at(size));
            api.write_u32(size, n + 7);
            set_last_error(0xdead);
            const u64 f = api.call("CryptEncodeObject", {encoding, type, info, out, size});
            line += "\t" + hex(f) + "\t" + hex(get_last_error()) + "\t" + hex(api.u32_at(size)) + "\t";
            if (f) line += bytes_hex(api.bytes_at(out, api.u32_at(size)));
        }
        r.check("enc_" + name, line);
    };
    auto blob = [&](const void* data, u32 n) { return api.put_blob(n ? api.put(data, n) : 0, n); };
    auto bit_blob = [&](const u8* data, u32 n, u32 unused) {
        const GuestAddr at = api.alloc(3 * ps, 8);
        api.write_u32(at, n);
        api.write_ptr(at + ps, n ? api.put(data, n) : 0);
        api.write_u32(at + 2 * ps, unused);
        return at;
    };
    const GuestAddr octets = blob("abc", 3);
    enc("octets", X509, 25, octets);
    enc("octets_empty", X509, 25, blob(nullptr, 0));
    enc("octets_enc0", 0, 25, octets);
    enc("octets_pkcs7", PKCS7, 25, octets);
    enc("octets_both", BOTH, 25, octets);
    const u8 bits[2] = {0xA0, 0x80};
    enc("bits3", X509, 26, bit_blob(bits, 2, 3));
    enc("bits0", X509, 26, bit_blob(bits, 2, 0));
    enc("bits_empty", X509, 26, bit_blob(nullptr, 0, 0));
    enc("bits7", X509, 26, bit_blob(bits, 2, 7));
    enc("bits8", X509, 26, bit_blob(bits, 2, 8));
    enc("bits_notrail", X509, 51, bit_blob(bits, 2, 0));
    const i32 ints[] = {0, 1, 127, 128, 255, 256, -1, -128, -129, 0x7fffffff, static_cast<i32>(0x80000000u)};
    for (int i = 0; i < 11; ++i) {
        const GuestAddr v = api.alloc(4, 4);
        api.write_u32(v, static_cast<u32>(ints[i]));
        enc(std::string("int_") + static_cast<char>('a' + i), X509, 27, v);
    }
    {
        const GuestAddr v = api.alloc(4, 4);
        api.write_u32(v, 128);
        enc("enumerated", X509, 29, v);
    }
    const u8 mb1[2] = {0x80, 0x00}, mb2[2] = {0xff, 0xff}, mb3[3] = {0x01, 0x00, 0x00}, mb4[1] = {0x80};
    const u8 mb5[2] = {0x00, 0x00}, mb6[3] = {0x00, 0x80, 0xff};
    enc("mbint_0080", X509, 28, blob(mb1, 2));
    enc("mbint_ffff", X509, 28, blob(mb2, 2));
    enc("mbint_000001", X509, 28, blob(mb3, 3));
    enc("mbint_80", X509, 28, blob(mb4, 1));
    enc("mbint_0000", X509, 28, blob(mb5, 2));
    enc("mbint_ff8000", X509, 28, blob(mb6, 3));
    enc("mbint_empty", X509, 28, blob(nullptr, 0));
    enc("mbuint_80", X509, 38, blob(mb4, 1));
    enc("mbuint_0080", X509, 38, blob(mb1, 2));
    enc("mbuint_ffff", X509, 38, blob(mb2, 2));
    enc("mbuint_0000", X509, 38, blob(mb5, 2));
    enc("mbuint_empty", X509, 38, blob(nullptr, 0));

    // FILETIMEs of the probe's SYSTEMTIMEs.
    auto ft = [&](u64 value) {
        const GuestAddr at = api.alloc(8, 8);
        api.write_u32(at, static_cast<u32>(value));
        api.write_u32(at + 4, static_cast<u32>(value >> 32));
        return at;
    };
    auto filetime = [](int y, int mo, int d, int h, int mi, int s, int ms) {
        std::tm tm{};
        tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d; tm.tm_hour = h; tm.tm_min = mi; tm.tm_sec = s;
        const i64 unix = timegm(&tm);
        return static_cast<u64>((unix + 11644473600ll) * 10000000ll + ms * 10000ll);
    };
    const GuestAddr t2011 = ft(filetime(2011, 6, 11, 1, 23, 45, 678));
    const GuestAddr t2051 = ft(filetime(2051, 1, 2, 3, 4, 5, 0));
    const GuestAddr t1949 = ft(filetime(1949, 12, 31, 23, 59, 59, 0));
    const GuestAddr t2049 = ft(filetime(2049, 12, 31, 23, 59, 59, 999));
    const GuestAddr signing = api.put_string("1.2.840.113549.1.9.5");
    enc("utc_2011", X509, 17, t2011);
    enc("utc_2051", X509, 17, t2051);
    enc("utc_1949", X509, 17, t1949);
    enc("utc_2049", X509, 17, t2049);
    enc("signtime_2011", X509, signing, t2011);
    enc("signtime_2051", X509, signing, t2051);
    enc("signtime_1949", X509, signing, t1949);
    enc("choice_2011", X509, 30, t2011);
    enc("choice_2051", X509, 30, t2051);

    auto usage = [&](std::vector<std::string> oids) {
        const GuestAddr list = api.alloc(oids.size() * ps + 1, 8);
        for (usize i = 0; i < oids.size(); ++i) api.write_ptr(list + i * ps, api.put_string(oids[i]));
        const GuestAddr at = api.alloc(2 * ps, 8);
        api.write_u32(at, static_cast<u32>(oids.size()));
        api.write_ptr(at + ps, oids.empty() ? 0 : list);
        return at;
    };
    const GuestAddr eku2 = usage({"1.3.6.1.5.5.7.3.1", "1.3.6.1.4.1.311.10.3.1"});
    enc("eku2", X509, 36, eku2);
    enc("eku0", X509, 36, usage({}));
    enc("eku_badoid", X509, 36, usage({"abc"}));
    enc("eku_firstarc3", X509, 36, usage({"3.1"}));
    enc("eku_bigarc", X509, 36, usage({"2.999.4294967295"}));
    enc("eku_byoid", X509, api.put_string("2.5.29.37"), eku2);
    {
        const GuestAddr oid = api.alloc(ps, 8);
        api.write_ptr(oid, api.put_string("1.2.840.113549.1.1.1"));
        enc("oid", X509, 73, oid);
    }
    const u8 null_param[2] = {0x05, 0x00};
    auto alg = [&](GuestAddr at, const char* oid, const u8* params, u32 n) {
        api.write_ptr(at, api.put_string(oid));
        api.write_u32(at + ps, n);
        api.write_ptr(at + 2 * ps, n ? api.put(params, n) : 0);
    };
    {
        const GuestAddr a = api.alloc(3 * ps, 8), b = api.alloc(3 * ps, 8);
        alg(a, "1.2.840.113549.1.1.11", nullptr, 0);
        alg(b, "1.2.840.113549.1.1.11", null_param, 2);
        enc("alg_noparam", X509, 74, a);
        enc("alg_null", X509, 74, b);
    }
    const GuestAddr leaf = r.context(kProbeLeafDer, sizeof kProbeLeafDer);
    const GuestAddr ec = r.context(kProbeEcDer, sizeof kProbeEcDer);
    const crypt32::CertLayout l(api.is64());
    enc("spki_rsa", X509, 8, r.info_of(leaf) + l.spki);
    enc("spki_ec", X509, 8, r.info_of(ec) + l.spki);
    {
        const GuestAddr copy = api.alloc(6 * ps, 8);
        const auto bytes = api.bytes_at(r.info_of(leaf) + l.spki, 6 * ps);
        EXPECT_TRUE(api.memory().write_bytes(copy, bytes.data(), bytes.size()).is_ok());
        api.write_u32(copy + ps, 0);
        enc("spki_noparam", X509, 8, copy);
    }
    // RSA p=61 q=53 (n = 0x0ca1, e = 17, d = 0x0ac1) blobs, as the probe lays them out.
    const std::vector<u8> capi_pub = {6, 2, 0, 0, 0, 0xa4, 0, 0, 'R', 'S', 'A', '1', 12, 0, 0, 0, 17, 0, 0, 0, 0xa1, 0x0c};
    enc("csp_pub", X509, 19, api.put(capi_pub.data(), capi_pub.size()));
    const std::vector<u8> capi_priv = {7, 2, 0, 0, 0, 0xa4, 0, 0, 'R', 'S', 'A', '2', 12, 0, 0, 0, 17, 0, 0, 0,
                                       0xa1, 0x0c, 61, 53, 53, 49, 38, 0xc1, 0x0a};
    enc("csp_priv", X509, 43, api.put(capi_priv.data(), capi_priv.size()));
    auto le32 = [](std::vector<u8>& v, u32 x) { for (int i = 0; i < 4; ++i) v.push_back(static_cast<u8>(x >> (8 * i))); };
    auto cng = [&](u32 magic, u32 cp, std::vector<u8> tail) {
        std::vector<u8> v;
        for (u32 x : {magic, 12u, 1u, 2u, cp, cp}) le32(v, x);
        v.insert(v.end(), tail.begin(), tail.end());
        return api.put(v.data(), v.size());
    };
    enc("cng_pub", X509, 72, cng(0x31415352, 0, {17, 0x0c, 0xa1}));
    enc("cng_priv", X509, 83, cng(0x32415352, 1, {17, 0x0c, 0xa1, 61, 53}));
    enc("cng_full", X509, 83, cng(0x33415352, 1, {17, 0x0c, 0xa1, 61, 53, 53, 49, 38, 0x0a, 0xc1}));
    enc("cng_pub_as_priv", X509, 83, cng(0x31415352, 0, {17, 0x0c, 0xa1}));
    {
        const GuestAddr pki = api.alloc(8 * ps, 8);
        api.write_u32(pki, 0);
        alg(pki + ps, "1.2.840.113549.1.1.1", null_param, 2);
        const u8 inner[5] = {0x30, 0x03, 0x02, 0x01, 0x00};
        api.write_u32(pki + 4 * ps, 5);
        api.write_ptr(pki + 5 * ps, api.put(inner, 5));
        enc("pkcs8", X509, 44, pki);
        api.write_u32(pki, 1);
        enc("pkcs8_v1", X509, 44, pki);
        api.write_u32(pki, 0);
        api.write_u32(pki + 2 * ps, 0);
        enc("pkcs8_noparam", X509, 44, pki);
    }
    enc("unknown_type", X509, 9999, octets);
    enc("unknown_oid", X509, api.put_string("1.2.3.4"), octets);

    const GuestAddr ppv = api.alloc(8, 8);
    set_last_error(0xdead);
    u64 ok = api.call("CryptEncodeObjectEx", {X509, 25, octets, 0x8000, 0, ppv, size});
    std::string line = "encex_alloc\t" + hex(ok) + "\t" + hex(get_last_error()) + "\t" + hex(api.u32_at(size)) + "\t";
    if (ok) {
        const GuestAddr block = static_cast<GuestAddr>(api.ptr_at(ppv));
        line += bytes_hex(api.bytes_at(block, api.u32_at(size))) + "\t" + hex(api.local_size(block) >= api.u32_at(size));
    }
    r.check("encex_alloc", line);
    api.write_u32(size, 64);
    set_last_error(0xdead);
    ok = api.call("CryptEncodeObjectEx", {X509, 25, octets, 0, 0, out, size});
    r.check("encex_plain", "encex_plain\t" + hex(ok) + "\t" + hex(get_last_error()) + "\t" + hex(api.u32_at(size)));
    api.write_u32(size, 1);
    set_last_error(0xdead);
    ok = api.call("CryptEncodeObjectEx", {X509, 25, octets, 0, 0, out, size});
    r.check("encex_short", "encex_short\t" + hex(ok) + "\t" + hex(get_last_error()) + "\t" + hex(api.u32_at(size)));
    api.write_u32(size, 64);
    set_last_error(0xdead);
    ok = api.call("CryptEncodeObjectEx", {X509, 25, octets, 1, 0, out, size});
    r.check("encex_flag1", "encex_flag1\t" + hex(ok) + "\t" + hex(get_last_error()) + "\t" + hex(api.u32_at(size)));
}

// ---------------------------------------------------------------- import
void import(Replay& r, BcryptManager& bcrypt) {
    auto& api = r.api;
    const u32 ps = r.ps();
    api.manager().set_bcrypt(&bcrypt);
    const GuestAddr leaf = r.context(kProbeLeafDer, sizeof kProbeLeafDer);
    const GuestAddr ec = r.context(kProbeEcDer, sizeof kProbeEcDer);
    const crypt32::CertLayout l(api.is64());
    const GuestAddr leaf_spki = r.info_of(leaf) + l.spki, ec_spki = r.info_of(ec) + l.spki;
    auto spki_copy = [&](GuestAddr from) {
        const GuestAddr at = api.alloc(6 * ps, 8);
        const auto bytes = api.bytes_at(from, 6 * ps);
        EXPECT_TRUE(api.memory().write_bytes(at, bytes.data(), bytes.size()).is_ok());
        return at;
    };
    const GuestAddr badoid = spki_copy(leaf_spki);
    api.write_ptr(badoid, api.put_string("1.2.3.4"));
    const GuestAddr trunc = spki_copy(leaf_spki);
    api.write_u32(trunc + 3 * ps, 20);
    const u32 prov = capi::acquire_verify_rsa_aes_provider();
    const GuestAddr key = api.alloc(8, 8);
    struct C { const char* n; u64 p; u32 enc; GuestAddr info; };
    const C cases[] = {
        {"imp_rsa", prov, X509, leaf_spki}, {"imp_rsa_both", prov, BOTH, leaf_spki},
        {"imp_rsa_enc0", prov, 0, leaf_spki}, {"imp_rsa_pkcs7", prov, PKCS7, leaf_spki},
        {"imp_ec", prov, X509, ec_spki}, {"imp_badoid", prov, X509, badoid}, {"imp_trunc", prov, X509, trunc},
        {"imp_noprov", 0, X509, leaf_spki}, {"imp_badprov", 0x1234, X509, leaf_spki},
    };
    for (const auto& c : cases) {
        api.write_ptr(key, 0x77);
        set_last_error(0xdead);
        const u64 ok = api.call("CryptImportPublicKeyInfo", {c.p, c.enc, c.info, key});
        const u64 h = api.ptr_at(key);
        std::string line = r.head(c.n, ok) + "\t" + (h == 0x77 ? "untouched" : h ? "set" : "null");
        if (ok) {
            // The key as CryptExportKey(PUBLICKEYBLOB) serialises it.
            auto& state = capi::crypt_state();
            std::lock_guard lock(state.mtx);
            const auto& k = state.keys.at(static_cast<u32>(h));
            std::vector<u8> blob = {0x06, 0x02, 0, 0};
            auto le = [&](u32 v) { for (int i = 0; i < 4; ++i) blob.push_back(static_cast<u8>(v >> (8 * i))); };
            le(k.alg_id); le(0x31415352); le(static_cast<u32>(k.modulus_be.size() * 8)); le(k.pubexp);
            blob.insert(blob.end(), k.modulus_be.rbegin(), k.modulus_be.rend());
            line += "\t" + hex(k.alg_id) + "\t" + hex(k.modulus_be.size() * 8) + "\t1\t" + hex(blob.size()) + "\t" +
                    bytes_hex(blob);
        }
        r.check(c.n, line);
    }
    const GuestAddr ecbad = spki_copy(ec_spki);
    const u8 curve_bad[10] = {0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x09};
    api.write_u32(ecbad + ps, 10);
    api.write_ptr(ecbad + 2 * ps, api.put(curve_bad, 10));
    struct X { const char* n; u32 enc; GuestAddr info; u32 flags; u64 aux; };
    const X xcases[] = {
        {"imp2_rsa", X509, leaf_spki, 0, 0}, {"imp2_rsa_both", BOTH, leaf_spki, 0, 0},
        {"imp2_rsa_enc0", 0, leaf_spki, 0, 0}, {"imp2_rsa_pkcs7", PKCS7, leaf_spki, 0, 0},
        {"imp2_rsa_sign", X509, leaf_spki, 0x80000000u, 0}, {"imp2_rsa_encrypt", X509, leaf_spki, 0x40000000u, 0},
        {"imp2_rsa_flag1", X509, leaf_spki, 1, 0}, {"imp2_rsa_aux", X509, leaf_spki, 0, 0x10},
        {"imp2_ec", X509, ec_spki, 0, 0}, {"imp2_ec_sign", X509, ec_spki, 0x80000000u, 0},
        {"imp2_ec_encrypt", X509, ec_spki, 0x40000000u, 0}, {"imp2_ec_badcurve", X509, ecbad, 0, 0},
        {"imp2_badoid", X509, badoid, 0, 0}, {"imp2_trunc", X509, trunc, 0, 0},
    };
    Marshaler m(api.memory());
    m.attach_cpu(api.cpu());
    for (const auto& c : xcases) {
        api.write_ptr(key, 0x77);
        set_last_error(0xdead);
        const u64 ok = api.call("CryptImportPublicKeyInfoEx2", {c.enc, c.info, c.flags, c.aux, key});
        const u64 h = api.ptr_at(key);
        std::string line = r.head(c.n, ok) + "\t" + (h == 0x77 ? "untouched" : h ? "set" : "null");
        if (ok) {
            const GuestAddr outb = api.alloc(1024, 8), got = api.alloc(4, 4);
            const GuestAddr lenp = api.put_wstring(u"KeyLength"), namep = api.put_wstring(u"AlgorithmName");
            const GuestAddr len = api.alloc(4, 4), name = api.alloc(64, 8);
            (void)bcrypt.bcrypt_get_property(m, static_cast<u32>(h), lenp, len, 4, got, 0);
            (void)bcrypt.bcrypt_get_property(m, static_cast<u32>(h), namep, name, 64, got, 0);
            const bool rsa = c.info == leaf_spki;
            const u32 st = bcrypt.bcrypt_export_key(m, static_cast<u32>(h), 0,
                                                    api.put_wstring(rsa ? u"RSAPUBLICBLOB" : u"ECCPUBLICBLOB"),
                                                    outb, 1024, got, 0);
            line += "\t" + hex(api.u32_at(len)) + "\t" + api.wstring_at(name) + "\t" + hex(st) + "\t" +
                    hex(api.u32_at(got)) + "\t" + (st == 0 ? bytes_hex(api.bytes_at(outb, api.u32_at(got))) : "");
            (void)bcrypt.bcrypt_destroy_key(static_cast<u32>(h));
        }
        r.check(c.n, line);
    }
}

// ---------------------------------------------------------------- messages
struct Stream {
    u32 calls{0}, bytes{0}, finals{0}, arg_ok{0};
    std::vector<u8> head;
    std::vector<std::pair<u32, u32>> sizes;
    void reset() { *this = Stream{}; }
    std::string list() const {
        std::string out;
        for (usize i = 0; i < sizes.size() && i < 8; ++i) out += "\t" + hex(sizes[i].first) + ":" + hex(sizes[i].second);
        return out;
    }
    std::string head8() const {
        std::vector<u8> h = head;
        h.resize(8, 0);
        return bytes_hex(h);
    }
};

void messages(Replay& r) {
    auto& api = r.api;
    auto stream = std::make_shared<Stream>();
    const GuestAddr callback = 0x7E570000;
    api.manager().set_guest_function_caller([&api, stream, callback](GuestAddr fn, const u64* args, usize n) -> u64 {
        EXPECT_EQ(fn, callback);
        EXPECT_EQ(n, 4u);
        auto& s = *stream;
        if (args[0] == 0x5150) ++s.arg_ok;
        const auto data = api.bytes_at(static_cast<GuestAddr>(args[1]), static_cast<usize>(args[2]));
        for (u8 b : data) if (s.head.size() < 8) s.head.push_back(b);
        if (s.sizes.size() < 8) s.sizes.emplace_back(static_cast<u32>(args[2]), static_cast<u32>(args[3]));
        ++s.calls; s.bytes += static_cast<u32>(args[2]); if (args[3]) ++s.finals;
        return 1;
    });
    // The PE's certificate table: WIN_CERTIFICATE then the PKCS #7 blob.
    const auto pe = file_bytes(fixtures() / "pe" / "crypt_wvt_badsig.exe");
    ASSERT_FALSE(pe.empty());
    auto rd32 = [&](usize at) { return static_cast<u32>(pe[at] | (pe[at + 1] << 8) | (pe[at + 2] << 16) | (pe[at + 3] << 24)); };
    const u32 nt = rd32(0x3c);
    const u16 magic = static_cast<u16>(pe[nt + 24] | (pe[nt + 25] << 8));
    const u32 dd = nt + 24 + (magic == 0x20b ? 112 : 96);
    const u32 cert_off = rd32(dd + 32);
    const std::vector<u8> p7(pe.begin() + cert_off + 8, pe.begin() + cert_off + rd32(cert_off));
    const GuestAddr p7g = api.put(p7.data(), p7.size());
    const u32 p7n = static_cast<u32>(p7.size());
    static const u8 data_ci[] = {0x30, 0x13, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x07,
                                 0x01, 0xa0, 0x06, 0x04, 0x04, 0x61, 0x62, 0x63, 0x64};
    static const u8 bare_octets[] = {0x04, 0x04, 0x61, 0x62, 0x63, 0x64};
    static const u8 junk[] = {0x04, 0x02, 0x01, 0x02};
    static const u8 unknown_ci[] = {0x30, 0x0d, 0x06, 0x03, 0x2a, 0x03, 0x04, 0xa0, 0x06, 0x04, 0x04, 0x61, 0x62, 0x63, 0x64};
    const GuestAddr data_g = api.put(data_ci, sizeof data_ci), bare_g = api.put(bare_octets, sizeof bare_octets);
    const GuestAddr out = api.alloc(16384, 16), size = api.alloc(4, 4);
    auto params = [&](const std::string& name, u64 msg) {
        static const u32 ids[] = {1, 2, 4, 5, 11, 3, 13, 7};
        for (const u32 id : ids) {
            api.write_u32(size, 16384);
            set_last_error(0xdead);
            const u64 ok = api.call("CryptMsgGetParam", {msg, id, 0, out, size});
            const std::string key = name + "_p" + hex(id);
            std::string line = r.head(key, ok) + "\t";
            if (ok) {
                const u32 n = api.u32_at(size);
                line += hex(n) + "\t";
                if (id == 4) line += api.cstring_at(out);
                else if (id == 7) line += "-";
                else if (n <= 4) line += bytes_hex(api.bytes_at(out, n));
                else if (id == 2 && n <= 64) line += bytes_hex(api.bytes_at(out, n));
                else line += bytes_hex(api.bytes_at(out, 8));
            }
            r.check(key, line);
        }
    };
    auto open = [&](u32 enc, u32 flags, u32 type, u64 prov, GuestAddr recipient, GuestAddr si) {
        return api.call("CryptMsgOpenToDecode", {enc, flags, type, prov, recipient, si});
    };
    auto update = [&](const std::string& name, u64 msg, GuestAddr p, u32 n, u32 final) {
        set_last_error(0xdead);
        const u64 ok = api.call("CryptMsgUpdate", {msg, p, n, final});
        r.check(name, r.head(name, ok));
    };
    set_last_error(0xdead);
    u64 msg = open(BOTH, 0, 0, 0, 0, 0);
    r.check("msg_open", "msg_open\t" + hex(msg != 0) + "\t" + hex(get_last_error()));
    params("msg_fresh", msg);
    update("msg_update", msg, p7g, p7n, 1);
    params("msg_signed", msg);
    update("msg_update_again", msg, p7g, p7n, 1);
    (void)api.call("CryptMsgClose", {msg});
    msg = open(BOTH, 0, 0, 0, 0, 0);
    update("msg_chunk1", msg, p7g, 100, 0);
    params("msg_partial", msg);
    update("msg_chunk2", msg, p7g + 100, p7n - 100, 1);
    params("msg_chunked", msg);
    (void)api.call("CryptMsgClose", {msg});
    struct One { const char* n; GuestAddr p; u32 len; u32 type; };
    for (const One c : {One{"msg_truncated_final", p7g, 100, 0}, One{"msg_empty_final", p7g, 0, 0},
                        One{"msg_junk", api.put(junk, sizeof junk), sizeof junk, 0},
                        One{"msg_unknown_type", api.put(unknown_ci, sizeof unknown_ci), sizeof unknown_ci, 0},
                        One{"msg_data_typed_wrapped", data_g, sizeof data_ci, 1},
                        One{"msg_signed_typed_wrapped", p7g, p7n, 2},
                        One{"msg_data_typed_signed", p7g, p7n, 1}}) {
        msg = open(BOTH, 0, c.type, 0, 0, 0);
        update(c.n, msg, c.p, c.len, 1);
        (void)api.call("CryptMsgClose", {msg});
    }
    msg = open(BOTH, 0, 0, 0, 0, 0);
    update("msg_data", msg, data_g, sizeof data_ci, 1);
    params("msg_data", msg);
    (void)api.call("CryptMsgClose", {msg});
    msg = open(BOTH, 0, 1, 0, 0, 0);
    update("msg_data_bare", msg, bare_g, sizeof bare_octets, 1);
    params("msg_data_bare", msg);
    (void)api.call("CryptMsgClose", {msg});
    {
        usize at = 2 + ((p7[1] & 0x80) ? (p7[1] & 0x7f) : 0);
        at += 2 + p7[at + 1];
        at += 2 + ((p7[at + 1] & 0x80) ? (p7[at + 1] & 0x7f) : 0);
        msg = open(BOTH, 0, 2, 0, 0, 0);
        update("msg_signed_bare", msg, p7g + at, p7n - static_cast<u32>(at), 1);
        params("msg_signed_bare", msg);
        (void)api.call("CryptMsgClose", {msg});
    }
    for (const u32 t : {3u, 4u, 5u, 6u, 7u, 99u}) {
        set_last_error(0xdead);
        msg = open(BOTH, 0, t, 0, 0, 0);
        const std::string key = "msg_open_type" + hex(t);
        r.check(key, key + "\t" + hex(msg != 0) + "\t" + hex(get_last_error()));
        if (msg) (void)api.call("CryptMsgClose", {msg});
    }
    for (const u32 e : {X509, PKCS7, 0u, 0x20000u}) {
        set_last_error(0xdead);
        msg = open(e, 0, 0, 0, 0, 0);
        const std::string key = "msg_open_enc" + hex(e);
        std::string line = key + "\t" + hex(msg != 0) + "\t" + hex(get_last_error());
        if (msg) {
            set_last_error(0xdead);
            const u64 ok = api.call("CryptMsgUpdate", {msg, data_g, sizeof data_ci, 1});
            line += "\t" + hex(ok) + "\t" + hex(get_last_error());
            (void)api.call("CryptMsgClose", {msg});
        }
        r.check(key, line);
    }
    set_last_error(0xdead);
    msg = open(BOTH, 0, 0, 0, api.alloc(64, 8), 0);
    r.check("msg_open_recipient", "msg_open_recipient\t" + hex(msg != 0) + "\t" + hex(get_last_error()));
    set_last_error(0xdead);
    msg = open(BOTH, 0x10000, 0, 0, 0, 0);
    r.check("msg_open_flag10000", "msg_open_flag10000\t" + hex(msg != 0) + "\t" + hex(get_last_error()));
    (void)api.call("CryptMsgClose", {msg});
    {
        const u32 prov = capi::acquire_verify_rsa_aes_provider();
        set_last_error(0xdead);
        msg = open(BOTH, 0x8000, 0, prov, 0, 0);
        std::string line = "msg_open_release\t" + hex(msg != 0) + "\t" + hex(get_last_error());
        line += "\t" + hex(api.call("CryptMsgUpdate", {msg, data_g, sizeof data_ci, 1}));
        (void)api.call("CryptMsgClose", {msg});
        r.check("msg_open_release", line);
        std::lock_guard lock(capi::crypt_state().mtx);
        EXPECT_FALSE(capi::crypt_state().providers.contains(prov)) << "released on the final update";
    }
    msg = open(BOTH, 4, 0, 0, 0, 0);
    update("msg_detached_header", msg, p7g, p7n, 1);
    params("msg_detached", msg);
    update("msg_detached_data1", msg, api.put("abcd", 4), 4, 0);
    update("msg_detached_data2", msg, api.put("efgh", 4), 4, 1);
    update("msg_detached_data3", msg, api.put("ijkl", 4), 4, 1);
    params("msg_detached_done", msg);
    (void)api.call("CryptMsgClose", {msg});
    msg = open(BOTH, 4, 0, 0, 0, 0);
    update("msg_detached_data_msg", msg, data_g, sizeof data_ci, 1);
    (void)api.call("CryptMsgClose", {msg});

    const u32 ps = r.ps();
    auto stream_info = [&](u32 cb, GuestAddr fn) {
        const GuestAddr si = api.alloc(3 * ps, 8);
        api.write_u32(si, cb);
        api.write_ptr(si + ps, fn);
        api.write_ptr(si + 2 * ps, 0x5150);
        return si;
    };
    const GuestAddr si = stream_info(0xFFFFFFFF, callback);
    struct S { const char* n; GuestAddr p; u32 len, split, type; };
    for (const S c : {S{"msg_stream_data", data_g, sizeof data_ci, 0, 0},
                      S{"msg_stream_data_split", data_g, sizeof data_ci, 7, 0},
                      S{"msg_stream_signed", p7g, p7n, 0, 0},
                      S{"msg_stream_signed_split", p7g, p7n, 300, 0},
                      S{"msg_stream_data_bare", bare_g, sizeof bare_octets, 0, 1},
                      S{"msg_stream_data_split19", data_g, sizeof data_ci, 19, 0},
                      S{"msg_stream_signed_split40", p7g, p7n, 40, 0}}) {
        stream->reset();
        set_last_error(0xdead);
        msg = open(BOTH, 0, c.type, 0, 0, si);
        const std::string open_key = std::string(c.n) + "_open";
        r.check(open_key, open_key + "\t" + hex(msg != 0) + "\t" + hex(get_last_error()));
        if (c.split) {
            set_last_error(0xdead);
            const u64 ok = api.call("CryptMsgUpdate", {msg, c.p, c.split, 0});
            const std::string key = std::string(c.n) + "_u1";
            r.check(key, key + "\t" + hex(ok) + "\t" + hex(get_last_error()) + "\t" + hex(stream->calls) + "\t" +
                             hex(stream->bytes) + stream->list());
        }
        set_last_error(0xdead);
        const u64 ok = api.call("CryptMsgUpdate", {msg, c.p + c.split, c.len - c.split, 1});
        r.check(c.n, std::string(c.n) + "\t" + hex(ok) + "\t" + hex(get_last_error()) + "\t" + hex(stream->calls) +
                         "\t" + hex(stream->bytes) + "\t" + hex(stream->finals) + "\t" + hex(stream->arg_ok) + "\t" +
                         stream->head8() + stream->list());
        params(c.n, msg);
        (void)api.call("CryptMsgClose", {msg});
    }
    stream->reset();
    msg = open(BOTH, 0, 0, 0, 0, stream_info(4, callback));
    set_last_error(0xdead);
    u64 ok = api.call("CryptMsgUpdate", {msg, data_g, sizeof data_ci, 1});
    r.check("msg_stream_sized", "msg_stream_sized\t" + hex(ok) + "\t" + hex(get_last_error()) + "\t" +
                                    hex(stream->calls) + "\t" + hex(stream->bytes) + "\t" + hex(stream->finals) +
                                    stream->list());
    (void)api.call("CryptMsgClose", {msg});
    set_last_error(0xdead);
    msg = open(BOTH, 0, 0, 0, 0, stream_info(0xFFFFFFFF, 0));
    std::string line = "msg_stream_nocb_open\t" + hex(msg != 0) + "\t" + hex(get_last_error());
    set_last_error(0xdead);
    ok = api.call("CryptMsgUpdate", {msg, data_g, sizeof data_ci, 1});
    line += "\t" + hex(ok) + "\t" + hex(get_last_error());
    r.check("msg_stream_nocb_open", line);
    (void)api.call("CryptMsgClose", {msg});
}

// ---------------------------------------------------------------- catalog admin
void catadmin(Replay& r) {
    auto& api = r.api;
    const std::string dir = (std::filesystem::temp_directory_path() /
                             ("vitreo-catadmin-" + std::to_string(::getpid()) + (api.is64() ? "-64" : "-32")))
                                .string();
    std::filesystem::create_directories(dir);
    std::filesystem::copy_file(fixtures() / "pe" / "crypt_wvt_badsig.exe", dir + "/crypt_wvt_badsig.exe",
                               std::filesystem::copy_options::overwrite_existing);
    for (const char* n : {"cab_signed.cab", "cab_unsigned.cab"})
        std::filesystem::copy_file(fixtures() / "cab" / n, std::string(dir) + "/" + n,
                                   std::filesystem::copy_options::overwrite_existing);
    std::filesystem::copy_file(fixtures() / "msi" / "msi_sha1.msi", dir + "/msi_sha1.msi",
                               std::filesystem::copy_options::overwrite_existing);
    { std::ofstream(dir + "/cat_plain.txt", std::ios::binary) << "vitreo catalog hash probe\r\n"; }
    { std::ofstream(dir + "/cat_empty.txt", std::ios::binary); }
    capsule::Vfs vfs;
    ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(dir)).is_ok());
    HandleTable handles;
    FileManager files(vfs, handles, api.memory());
    handles.set_close_callback([&files](Handle h, HandleType t, void* o) { return files.on_handle_close(h, t, o); });
    api.manager().set_file_manager(&files);
    const u32 ps = r.ps();
    const GuestAddr out = api.alloc(8, 8);
    const GuestAddr driver = api.put(std::vector<u8>{0xc3, 0xe6, 0x50, 0xf7, 0xee, 0x38, 0xd1, 0x11, 0x85, 0xe5,
                                                      0x00, 0xc0, 0x4f, 0xc2, 0x95, 0xee}.data(), 16);
    const GuestAddr bogus = api.put(std::vector<u8>{0x78, 0x56, 0x34, 0x12, 0x34, 0x12, 0x34, 0x12, 1, 2, 3, 4,
                                                     5, 6, 7, 8}.data(), 16);
    // CERT_STRONG_SIGN_PARA {cbSize; dwInfoChoice = CERT_STRONG_SIGN_OID_INFO_CHOICE;
    // pszOID = szOID_CERT_STRONG_SIGN_OS_1}.
    const GuestAddr strong = api.alloc(16, 8);
    api.write_u32(strong, 8 + ps);
    api.write_u32(strong + 4, 2);
    api.write_ptr(strong + 8, api.put_string("1.3.6.1.4.1.311.72.1.1"));
    auto w = [&](const char16_t* s) { return s ? api.put_wstring(s) : GuestAddr{0}; };
    struct A { const char* n; GuestAddr g; GuestAddr alg; GuestAddr pol; u32 flags; bool null_out; };
    const A cases[] = {
        {"cat_acq2_default", 0, 0, 0, 0, false}, {"cat_acq2_driver", driver, 0, 0, 0, false},
        {"cat_acq2_bogus_subsystem", bogus, 0, 0, 0, false}, {"cat_acq2_sha1", 0, w(u"SHA1"), 0, 0, false},
        {"cat_acq2_sha256", 0, w(u"SHA256"), 0, 0, false}, {"cat_acq2_sha256_lower", 0, w(u"sha256"), 0, 0, false},
        {"cat_acq2_sha384", 0, w(u"SHA384"), 0, 0, false}, {"cat_acq2_sha512", 0, w(u"SHA512"), 0, 0, false},
        {"cat_acq2_md5", 0, w(u"MD5"), 0, 0, false}, {"cat_acq2_bogus_alg", 0, w(u"BOGUS"), 0, 0, false},
        {"cat_acq2_strong", 0, 0, strong, 0, false}, {"cat_acq2_strong_sha1", 0, w(u"SHA1"), strong, 0, false},
        {"cat_acq2_flags1", 0, 0, 0, 1, false}, {"cat_acq2_null_out", 0, 0, 0, 0, true},
    };
    std::vector<u64> ctx(14, 0);
    for (usize i = 0; i < 14; ++i) {
        const auto& c = cases[i];
        api.write_ptr(out, 0x77);
        set_last_error(0xdead);
        const u64 ok = api.call("CryptCATAdminAcquireContext2", {c.null_out ? 0 : out, c.g, c.alg, c.pol, c.flags});
        const u64 h = api.ptr_at(out);
        r.check(c.n, r.head(c.n, ok) + "\t" + (c.null_out || h == 0x77 ? "untouched" : h ? "set" : "null"));
        if (ok && !c.null_out) ctx[i] = h;
    }
    set_last_error(0xdead);
    u64 ok = api.call("CryptCATAdminAcquireContext", {out, 0, 0});
    const u64 v1 = api.ptr_at(out);
    r.check("cat_acq1", r.head("cat_acq1", ok));
    set_last_error(0xdead);
    r.check("cat_acq1_flags1", r.head("cat_acq1_flags1", api.call("CryptCATAdminAcquireContext", {out, 0, 1})));

    const GuestAddr size = api.alloc(4, 4), hash = api.alloc(64, 8);
    auto hex_hash = [&](u32 n) { return bytes_hex(api.bytes_at(hash, n)); };
    auto position = [&](Handle h) {
        return files.vfs().seek(files.vfs_handle_for(h), 0, capsule::SeekOrigin::Current).value_or(~0ull);
    };
    struct F { const char* path; const char* name; };
    const F list[] = {{"C:\\cat_plain.txt", "plain"}, {"C:\\cat_empty.txt", "empty"},
                      {"C:\\crypt_wvt_badsig.exe", "pe"}, {"C:\\cab_signed.cab", "cab"},
                      {"C:\\cab_unsigned.cab", "cab_unsigned"}, {"C:\\msi_sha1.msi", "msi"}};
    for (const auto& f : list) {
        const Handle h = files.create_file(f.path, 0x80000000u, 1, 3, 0);
        ASSERT_NE(h, 0u) << f.path;
        struct Ctx { const char* n; u64 c; };
        for (const Ctx c : {Ctx{"sha1", ctx[3]}, Ctx{"sha256", ctx[4]}, Ctx{"default", ctx[0]}, Ctx{"sha512", ctx[7]}}) {
            if (!c.c) continue;
            api.write_u32(size, 0);
            set_last_error(0xdead);
            const u64 q = api.call("CryptCATAdminCalcHashFromFileHandle2", {c.c, h, size, 0, 0});
            const u32 qe = get_last_error(), qs = api.u32_at(size);
            (void)files.vfs().seek(files.vfs_handle_for(h), 7, capsule::SeekOrigin::Begin);
            api.write_u32(size, 64);
            set_last_error(0xdead);
            const u64 g = api.call("CryptCATAdminCalcHashFromFileHandle2", {c.c, h, size, hash, 0});
            const u32 ge = get_last_error();
            const std::string key = std::string("cat_calc2_") + f.name + "_" + c.n;
            r.check(key, key + "\t" + hex(q) + "\t" + hex(qe) + "\t" + hex(qs) + "\t" + hex(g) + "\t" + hex(ge) + "\t" +
                             hex(api.u32_at(size)) + "\t" + (g ? hex_hash(api.u32_at(size)) : "") + "\t" +
                             hex(position(h)));
        }
        api.write_u32(size, 0);
        set_last_error(0xdead);
        const u64 q = api.call("CryptCATAdminCalcHashFromFileHandle", {h, size, 0, 0});
        const u32 qe = get_last_error(), qs = api.u32_at(size);
        api.write_u32(size, 64);
        set_last_error(0xdead);
        const u64 g = api.call("CryptCATAdminCalcHashFromFileHandle", {h, size, hash, 0});
        const std::string key = std::string("cat_calc1_") + f.name;
        r.check(key, key + "\t" + hex(q) + "\t" + hex(qe) + "\t" + hex(qs) + "\t" + hex(g) + "\t" +
                         hex(get_last_error()) + "\t" + hex(api.u32_at(size)) + "\t" + (g ? hex_hash(api.u32_at(size)) : ""));
        if (std::string(f.name) == "plain") {
            auto one = [&](const char* name, const std::function<u64()>& invoke, bool show_size) {
                set_last_error(0xdead);
                const u64 s = invoke();
                std::string line = r.head(name, s);
                if (show_size) line += "\t" + hex(api.u32_at(size));
                r.check(name, line);
            };
            api.write_u32(size, 4);
            one("cat_calc2_small", [&] { return api.call("CryptCATAdminCalcHashFromFileHandle2", {ctx[0], h, size, hash, 0}); }, true);
            api.write_u32(size, 64);
            one("cat_calc2_flags1", [&] { return api.call("CryptCATAdminCalcHashFromFileHandle2", {ctx[0], h, size, hash, 1}); }, true);
            one("cat_calc2_null_size", [&] { return api.call("CryptCATAdminCalcHashFromFileHandle2", {ctx[0], h, 0, hash, 0}); }, false);
            api.write_u32(size, 64);
            one("cat_calc2_null_ctx", [&] { return api.call("CryptCATAdminCalcHashFromFileHandle2", {0, h, size, hash, 0}); }, true);
            api.write_u32(size, 4);
            one("cat_calc1_small", [&] { return api.call("CryptCATAdminCalcHashFromFileHandle", {h, size, hash, 0}); }, true);
            api.write_u32(size, 64);
            one("cat_calc1_flags1", [&] { return api.call("CryptCATAdminCalcHashFromFileHandle", {h, size, hash, 1}); }, true);
        }
        (void)files.close_file(h);
    }
    auto bad_file = [&](const char* name, const char* fn, u64 file, bool v2) {
        api.write_u32(size, 64);
        set_last_error(0xdead);
        const u64 s = v2 ? api.call(fn, {ctx[0], file, size, hash, 0}) : api.call(fn, {file, size, hash, 0});
        r.check(name, r.head(name, s) + "\t" + hex(api.u32_at(size)));
    };
    bad_file("cat_calc2_null_file", "CryptCATAdminCalcHashFromFileHandle2", 0, true);
    bad_file("cat_calc2_invalid_file", "CryptCATAdminCalcHashFromFileHandle2", api.is64() ? ~0ull : 0xFFFFFFFFull, true);
    const Handle event = handles.allocate(HandleType::Event, nullptr);
    bad_file("cat_calc2_event", "CryptCATAdminCalcHashFromFileHandle2", event, true);
    bad_file("cat_calc1_null_file", "CryptCATAdminCalcHashFromFileHandle", 0, false);
    const Handle wo = files.create_file("C:\\cat_plain.txt", 0x40000000u, 3, 3, 0);
    EXPECT_EQ(handles.get_type(wo), HandleType::File) << "write-only open: " << get_last_error();
    bad_file("cat_calc2_writeonly", "CryptCATAdminCalcHashFromFileHandle2", wo, true);
    (void)files.close_file(wo);
    for (usize i = 0; i < 14; ++i) {
        if (!ctx[i]) continue;
        set_last_error(0xdead);
        ok = api.call("CryptCATAdminReleaseContext", {ctx[i], 0});
        if (i == 0) r.check("cat_release", r.head("cat_release", ok));
    }
    set_last_error(0xdead);
    r.check("cat_release_v1", r.head("cat_release_v1", api.call("CryptCATAdminReleaseContext", {v1, 0})));
    set_last_error(0xdead);
    r.check("cat_release_null", r.head("cat_release_null", api.call("CryptCATAdminReleaseContext", {0, 0})));
    api.manager().set_file_manager(nullptr);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void replay(bool is64) {
    Replay r(is64);
    ASSERT_FALSE(r.want.empty());
    BcryptManager bcrypt;
    certs(r);
    encode(r);
    import(r, bcrypt);
    messages(r);
    catadmin(r);
}

}  // namespace

TEST(Crypt32WineStaplesOracle, MatchesWindowsX64) { replay(true); }
TEST(Crypt32WineStaplesOracle, MatchesWindowsX86) { replay(false); }
