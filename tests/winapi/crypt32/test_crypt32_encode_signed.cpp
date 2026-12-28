// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_crypt32_encode_signed.cpp
/// @brief CryptEncodeObject(Ex) of certificates, CRLs, requests, extensions,
///        identifiers and bit strings: the cases of tools/oracle_probe/
///        crypt_encode_signed_probe.c against Windows' output
///        (tests/oracle_data/crypt_encode_signed_probe.expected).

#include "../../oracle_data/crypt_chain_certs.h"
#include "crypt32_api_harness.hpp"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <map>
#include <set>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::test;

namespace {

constexpr u32 kAlloc = 0x8000;
constexpr const char* kRsaSha256 = "1.2.840.113549.1.1.11";

u64 day(int year, int month, int d, int h, int m, int s, int ms = 0) {
    // Days from 1601-01-01 (proleptic Gregorian).
    const auto days = [](i64 y, i64 mo, i64 dd) {
        y -= mo <= 2;
        const i64 era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
        const i64 doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + dd - 1;
        return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy;
    };
    const i64 seconds = (days(year, month, d) - days(1601, 1, 1)) * 86400 + h * 3600 + m * 60 + s;
    return static_cast<u64>(seconds) * 10000000ull + static_cast<u64>(ms) * 10000ull;
}

/// The probe's rows: everything up to the flags column, then the answer.
const std::map<std::string, std::string>& expected() {
    static const auto rows = [] {
        std::map<std::string, std::string> out;
        std::ifstream in(std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "oracle_data" /
                         "crypt_encode_signed_probe.expected");
        EXPECT_TRUE(in.good());
        for (std::string line; std::getline(in, line);) {
            usize at = 0;
            for (int column = 0; column < 4 && at != std::string::npos; ++column) at = line.find('\t', at + (column ? 1 : 0));
            if (at != std::string::npos) out[line.substr(0, at)] = line.substr(at + 1);
        }
        return out;
    }();
    return rows;
}

using Bytes = std::vector<u8>;

class EncodeSigned : public testing::TestWithParam<bool> {
protected:
    CryptApi api{GetParam()};
    const u32 ps = api.ptr_size();
    const GuestAddr size_out = api.alloc(4), data_out = api.alloc(2048);
    std::set<std::string> seen;

    void blob(GuestAddr at, const Bytes& data) {
        api.write_u32(at, static_cast<u32>(data.size()));
        api.write_ptr(at + ps, data.empty() ? 0 : api.put(data.data(), data.size()));
    }
    void bits(GuestAddr at, const Bytes& data, u32 unused = 0) {
        blob(at, data);
        api.write_u32(at + 2 * ps, unused);
    }
    void text(GuestAddr at, const char* value) { api.write_ptr(at, value == nullptr ? 0 : api.put_string(value)); }
    void algorithm(GuestAddr at, const char* oid, const Bytes& parameters = {}) {
        text(at, oid);
        blob(at + ps, parameters);
    }
    void time(GuestAddr at, u64 value) {
        api.write_u32(at, static_cast<u32>(value));
        api.write_u32(at + 4, static_cast<u32>(value >> 32));
    }
    struct Extension {
        const char* oid;
        u32 critical;
        Bytes value;
    };
    /// {count; pointer to the extensions}
    void extensions(GuestAddr at, const std::vector<Extension>& list) {
        const GuestAddr array = api.alloc(list.size() * 4 * ps);
        for (usize i = 0; i < list.size(); ++i) {
            const GuestAddr one = array + i * 4 * ps;
            text(one, list[i].oid);
            api.write_u32(one + ps, list[i].critical);
            blob(one + 2 * ps, list[i].value);
        }
        api.write_u32(at, static_cast<u32>(list.size()));
        api.write_ptr(at + ps, array);
    }
    struct Attribute {
        const char* oid;
        std::vector<Bytes> values;
    };
    void attributes(GuestAddr at, const std::vector<Attribute>& list) {
        const GuestAddr array = api.alloc(list.size() * 3 * ps);
        for (usize i = 0; i < list.size(); ++i) {
            const GuestAddr one = array + i * 3 * ps, values = api.alloc(list[i].values.size() * 2 * ps);
            text(one, list[i].oid);
            api.write_u32(one + ps, static_cast<u32>(list[i].values.size()));
            for (usize v = 0; v < list[i].values.size(); ++v) blob(values + v * 2 * ps, list[i].values[v]);
            api.write_ptr(one + 2 * ps, values);
        }
        api.write_u32(at, static_cast<u32>(list.size()));
        api.write_ptr(at + ps, array);
    }

    std::string encode(u32 type, GuestAddr info, u32 flags) {
        api.write_u32(size_out, 2048);
        set_last_error(0xdead);
        const u64 ok = api.call("CryptEncodeObjectEx", {1, type, info, flags, 0, data_out, size_out});
        const u32 written = api.u32_at(size_out);
        return hex(ok) + "\t" + hex(get_last_error()) + "\t" + hex(written) + "\t" +
               (ok ? bytes_hex(api.bytes_at(data_out, written)) : "");
    }
    void check(const std::string& name, const std::string& variant, u32 type, GuestAddr info, u32 flags = 0) {
        const std::string key = name + "\t" + variant + "\t" + hex(type) + "\t" + hex(flags);
        const auto row = expected().find(key);
        ASSERT_NE(row, expected().end()) << key;
        EXPECT_EQ(encode(type, info, flags), row->second) << key;
        seen.insert(key);
    }
    /// Every row of these names in the probe's output was compared.
    void expect_all_seen(std::initializer_list<const char*> names) {
        for (const auto& [key, value] : expected()) {
            for (const char* name : names) {
                if (key.rfind(std::string(name) + "\t", 0) == 0) EXPECT_TRUE(seen.contains(key)) << key;
            }
        }
    }

    // CERT_INFO's members.
    struct Info {
        GuestAddr at;
        u32 ps;
        GuestAddr version() const { return at; }
        GuestAddr serial() const { return at + ps; }
        GuestAddr signature() const { return at + 3 * ps; }
        GuestAddr issuer() const { return at + 6 * ps; }
        GuestAddr not_before() const { return at + 8 * ps; }
        GuestAddr not_after() const { return at + 8 * ps + 8; }
        GuestAddr subject() const { return at + 8 * ps + 16; }
        GuestAddr key() const { return at + 10 * ps + 16; }
        GuestAddr issuer_id() const { return at + 16 * ps + 16; }
        GuestAddr subject_id() const { return at + 19 * ps + 16; }
        GuestAddr extensions() const { return at + 22 * ps + 16; }
    };
    static inline const Bytes kName{0x30, 0x0c, 0x31, 0x0a, 0x30, 0x08, 0x06, 0x03, 0x55, 0x04, 0x03, 0x13, 0x01, 0x41};
    static inline const Bytes kEmptyName{0x30, 0x00}, kKey{0x30, 0x03, 0x02, 0x01, 0x05}, kNull{5, 0}, kSerial{0x34, 0x12},
        kValue{4, 1, 9}, kId{0x81, 0x82, 0x83};

    Info base() {
        const Info i{api.alloc(24 * ps + 16), ps};
        api.write_u32(i.version(), 2);
        blob(i.serial(), kSerial);
        algorithm(i.signature(), kRsaSha256, kNull);
        blob(i.issuer(), kName);
        blob(i.subject(), kEmptyName);
        time(i.not_before(), day(2020, 1, 2, 3, 4, 5, 678));
        time(i.not_after(), day(2055, 6, 7, 8, 9, 10));
        algorithm(i.key(), "1.2.840.113549.1.1.1", kNull);
        bits(i.key() + 3 * ps, kKey);
        return i;
    }
    void certificate(const char* variant, const std::function<void(const Info&)>& change) {
        const Info i = base();
        change(i);
        check("cert", variant, 2, i.at);
    }
};

TEST_P(EncodeSigned, CertificatesEncodeToTheBytesTheyCameFrom) {
    const auto same = [&](const char* name, std::span<const u8> der) {
        const GuestAddr context = static_cast<GuestAddr>(
            api.call("CertCreateCertificateContext", {1, api.put(der.data(), der.size()), der.size()}));
        ASSERT_NE(context, 0u) << name;
        const GuestAddr info = static_cast<GuestAddr>(api.ptr_at(context + 3 * ps));
        const GuestAddr size = api.alloc(4), out = api.alloc(2048);
        api.write_u32(size, 2048);
        ASSERT_EQ(api.call("CryptEncodeObjectEx", {1, 2, info, 0, 0, out, size}), 1u) << name;
        const Bytes encoded = api.bytes_at(out, api.u32_at(size));
        // Windows: "round" rows, always the bytes behind the outer header.
        ASSERT_LE(encoded.size() + 4, der.size()) << name;
        EXPECT_TRUE(std::equal(encoded.begin(), encoded.end(), der.begin() + 4)) << name;
    };
    same("root", kProbeRootDer);
    same("intermediate", kProbeIntermediateDer);
    same("leaf", kProbeLeafDer);
    same("codesign", kProbeCodeSignLeafDer);
    same("selfsigned", kProbeSelfSignedDer);
    same("noski", kProbeLegacyNoSkiDer);
    same("ec", kProbeEcDer);
}

TEST_P(EncodeSigned, CertificateInfo) {
    const auto version = [&](u32 v) { return [&, v](const Info& i) { api.write_u32(i.version(), v); }; };
    certificate("v3", [](const Info&) {});
    certificate("v1", version(0));
    certificate("v2", version(1));
    certificate("v4", version(3));
    certificate("v80", version(0x80));
    certificate("vneg", version(0xffffffff));
    const auto serial = [&](Bytes b) { return [&, b](const Info& i) { blob(i.serial(), b); }; };
    certificate("serial_none", serial({}));
    certificate("serial_zeros", serial({1, 0, 0, 0}));
    certificate("serial_neg", serial({0x80}));
    certificate("serial_neg2", serial({0xff, 0xff}));
    certificate("serial_pos", serial({0x80, 0}));
    const auto signature = [&](const char* oid, Bytes p) { return [&, oid, p](const Info& i) { algorithm(i.signature(), oid, p); }; };
    certificate("alg_noparam", signature(kRsaSha256, {}));
    certificate("alg_badoid", signature("zz", kNull));
    certificate("alg_empty", signature("", kNull));
    // Parameters go with the identifier.
    certificate("alg_nooid", signature(nullptr, kNull));
    certificate("alg_ecdsa", signature("1.2.840.10045.4.3.2", {}));
    certificate("alg_ed", signature("1.3.101.112", {}));
    certificate("issuer_none", [&](const Info& i) { blob(i.issuer(), {}); });
    certificate("subject_none", [&](const Info& i) { blob(i.subject(), {}); });
    certificate("issuer_junk", [&](const Info& i) { blob(i.issuer(), kValue); });
    const auto before = [&](u64 t) { return [&, t](const Info& i) { time(i.not_before(), t); }; };
    const auto after = [&](u64 t) { return [&, t](const Info& i) { time(i.not_after(), t); }; };
    certificate("time_1949", before(day(1949, 12, 31, 23, 59, 59)));
    certificate("time_1950", before(day(1950, 1, 1, 0, 0, 0)));
    certificate("time_2049", after(day(2049, 12, 31, 23, 59, 59, 999)));
    certificate("time_2050", after(day(2050, 1, 1, 0, 0, 0)));
    certificate("time_zero", before(0));
    certificate("time_one", before(1));
    certificate("time_max", after(0x7fffffffffffffffull));
    certificate("time_9999", after(day(9999, 12, 31, 23, 59, 59)));
    certificate("time_neg", after(~0ull));
    certificate("key_none", [&](const Info& i) { bits(i.key() + 3 * ps, {}); });
    certificate("key_unused", [&](const Info& i) { bits(i.key() + 3 * ps, kKey, 3); });
    certificate("key_noparam", [&](const Info& i) { algorithm(i.key(), "1.2.840.113549.1.1.1"); });
    certificate("key_nooid", [&](const Info& i) { algorithm(i.key(), nullptr, kNull); });
    certificate("key_ec_noparam", [&](const Info& i) { algorithm(i.key(), "1.2.840.10045.2.1"); });
    certificate("issuer_id", [&](const Info& i) { bits(i.issuer_id(), kId); });
    certificate("subject_id", [&](const Info& i) { bits(i.subject_id(), kId, 1); });
    certificate("both_ids_v1", [&](const Info& i) { api.write_u32(i.version(), 0); bits(i.issuer_id(), kId); bits(i.subject_id(), kId); });
    certificate("id_unused9", [&](const Info& i) { bits(i.issuer_id(), kId, 9); });
    const std::vector<Extension> one{{"2.5.29.14", 0, kValue}}, two{{"2.5.29.14", 1, kValue}, {"1.2.3", 5, {}}}, bad{{"x", 0, kValue}},
        none{{nullptr, 0, kValue}};
    certificate("ext_one", [&](const Info& i) { extensions(i.extensions(), one); });
    certificate("ext_two", [&](const Info& i) { extensions(i.extensions(), two); });
    certificate("ext_v1", [&](const Info& i) { api.write_u32(i.version(), 0); extensions(i.extensions(), one); });
    certificate("ext_bad", [&](const Info& i) { extensions(i.extensions(), bad); });
    certificate("ext_none", [&](const Info& i) { extensions(i.extensions(), none); });
    certificate("ext_count0", [&](const Info& i) { extensions(i.extensions(), one); api.write_u32(i.extensions(), 0); });
    const auto list = [&](const char* variant, const std::vector<Extension>& e) {
        const GuestAddr at = api.alloc(2 * ps);
        extensions(at, e);
        if (std::string(variant) == "count0") api.write_u32(at, 0);
        check("extensions", variant, 5, at);
    };
    list("empty", {});
    list("one", one);
    list("two", two);
    list("bad", bad);
    list("none", none);
    list("count0", one);
    expect_all_seen({"cert", "extensions"});
}

TEST_P(EncodeSigned, RevocationLists) {
    const GuestAddr c = api.alloc(10 * ps + 16);
    const GuestAddr this_update = c + 6 * ps, next_update = this_update + 8, entries = c + 6 * ps + 16, ext = c + 8 * ps + 16;
    const std::vector<Extension> one{{"2.5.29.14", 0, kValue}};
    algorithm(c + ps, kRsaSha256);
    blob(c + 4 * ps, kName);
    time(this_update, day(2020, 1, 2, 3, 4, 5));
    time(next_update, day(2055, 1, 2, 3, 4, 5));
    const u32 entry_size = 4 * ps + 8;
    const GuestAddr list = api.alloc(2 * entry_size);
    for (u32 k = 0; k < 2; ++k) {
        blob(list + k * entry_size, kSerial);
        time(list + k * entry_size + 2 * ps, day(2021, 1, 1, 0, 0, 0));
    }
    extensions(list + entry_size + 2 * ps + 8, one);
    api.write_ptr(entries + ps, list);
    for (u32 v = 0; v < 3; ++v) {
        api.write_u32(c, v);
        check("crl", v == 0 ? "v1" : v == 1 ? "v2" : "v3", 3, c);
    }
    api.write_u32(c, 1);
    time(next_update, 0);
    check("crl", "nonext", 3, c);
    time(next_update, 1);
    check("crl", "next1", 3, c);
    time(next_update, 0);
    time(this_update, 0);
    check("crl", "nothis", 3, c);
    time(this_update, day(2020, 1, 2, 3, 4, 5));
    api.write_u32(entries, 1);
    check("crl", "entry", 3, c);
    api.write_u32(entries, 2);
    check("crl", "entries", 3, c);
    api.write_u32(entries, 0);
    extensions(ext, one);
    check("crl", "ext", 3, c);
    api.write_u32(c, 0);
    check("crl", "ext_v1", 3, c);
    api.write_u32(entries, 2);
    check("crl", "entries_v1", 3, c);
    text(c + ps, "q");
    check("crl", "badoid", 3, c);
    expect_all_seen({"crl"});
}

TEST_P(EncodeSigned, Requests) {
    const GuestAddr r = api.alloc(11 * ps);
    const GuestAddr list = r + 9 * ps;
    blob(r + ps, kName);
    algorithm(r + 3 * ps, "1.2.840.113549.1.1.1", kNull);
    bits(r + 6 * ps, kKey);
    for (u32 v = 0; v < 3; ++v) {
        api.write_u32(r, v);
        check("request", v == 0 ? "v1" : v == 1 ? "v2" : "v3", 4, r);
    }
    api.write_u32(r, 0);
    const Attribute first{"1.2.3", {kValue}}, second{"1.2.4", {kValue, kEmptyName}};
    attributes(list, {first});
    check("request", "one", 4, r);
    attributes(list, {first, second});
    check("request", "two", 4, r);
    attributes(list, {{"1.2.5", {}}});
    check("request", "novalues", 4, r);
    attributes(list, {{"q", {kValue}}});
    check("request", "badoid", 4, r);
    api.write_u32(list, 0);
    blob(r + ps, {});
    check("request", "nosubject", 4, r);
    blob(r + ps, kName);
    text(r + 3 * ps, nullptr);
    check("request", "nokeyoid", 4, r);
    expect_all_seen({"request"});
}

TEST_P(EncodeSigned, SignedContent) {
    const GuestAddr c = api.alloc(8 * ps);
    const Bytes body{0x30, 0x03, 0x02, 0x01, 0x07}, signature{1, 2, 3, 4, 5};
    blob(c, body);
    algorithm(c + 2 * ps, kRsaSha256);
    bits(c + 5 * ps, signature);
    check("signed", "plain", 1, c);
    check("signed", "plain", 1, c, 8);
    algorithm(c + 2 * ps, kRsaSha256, kNull);
    check("signed", "param", 1, c);
    bits(c + 5 * ps, signature, 3);
    check("signed", "unused", 1, c);
    check("signed", "unused", 1, c, 8);
    bits(c + 5 * ps, {});
    check("signed", "nosig", 1, c);
    bits(c + 5 * ps, signature);
    blob(c, {});
    check("signed", "nobody", 1, c);
    blob(c, body);
    algorithm(c + 2 * ps, nullptr, kNull);
    check("signed", "nooid", 1, c);
    algorithm(c + 2 * ps, "1.2.840.10045.4.3.2");
    check("signed", "ecdsa", 1, c);
    check("signed", "ecdsa", 1, c, 8);
    expect_all_seen({"signed"});
}

TEST_P(EncodeSigned, Identifiers) {
    // CRYPT_PRIVATE_KEY_INFO takes a few strings Windows' other encoders
    // refuse ("1", "3.1", "1..2", "1.40"); Vitreo refuses them there too.
    const char* ids[] = {nullptr, "", "x", "1", "1.2", "3.1", "1.2.3 ", "1..2", "1.40"};
    for (u32 k = 0; k < 9; ++k) {
        const std::string name(1, static_cast<char>('0' + k));
        const GuestAddr id = api.alloc(ps);
        text(id, ids[k]);
        check("id_object", name, 73, id);
        const GuestAddr alg = api.alloc(3 * ps);
        algorithm(alg, ids[k]);
        check("id_algorithm", name, 74, alg);
        const GuestAddr key = api.alloc(6 * ps);
        algorithm(key, ids[k]);
        bits(key + 3 * ps, kNull);
        check("id_key", name, 8, key);
        const GuestAddr usage = api.alloc(2 * ps);
        api.write_u32(usage, 1);
        api.write_ptr(usage + ps, id);
        check("id_usage", name, 36, usage);
        const GuestAddr request = api.alloc(11 * ps);
        algorithm(request + 3 * ps, "1.2.3");
        attributes(request + 9 * ps, {{ids[k], {kNull}}});
        check("id_attribute", name, 4, request);
        const GuestAddr list = api.alloc(2 * ps);
        extensions(list, {{ids[k], 0, kNull}});
        check("id_extension", name, 5, list);
        if (k == 3 || k == 5 || k == 7 || k == 8) continue;
        const GuestAddr priv = api.alloc(7 * ps);
        algorithm(priv + ps, ids[k]);
        blob(priv + 4 * ps, kNull);
        check("id_private", name, 44, priv);
        const GuestAddr set = api.alloc(2 * ps);
        attributes(set, {{ids[k], {kNull}}});
        algorithm(priv + ps, "1.2.3");
        api.write_ptr(priv + 6 * ps, set);
        check("id_private_attribute", name, 44, priv);
    }
    expect_all_seen({"id_object", "id_algorithm", "id_key", "id_usage", "id_attribute", "id_extension"});
}

TEST_P(EncodeSigned, MissingParameters) {
    // Rows "without_null", group, identifier, how much longer a signature and
    // a public key are with a NULL than with no parameters.
    std::ifstream in(std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "oracle_data" /
                     "crypt_encode_signed_probe.expected");
    const auto length = [&](u32 type, GuestAddr info) {
        api.write_u32(size_out, 2048);
        EXPECT_EQ(api.call("CryptEncodeObjectEx", {1, type, info, 0, 0, data_out, size_out}), 1u);
        return api.u32_at(size_out);
    };
    const GuestAddr content = api.alloc(8 * ps), key = api.alloc(6 * ps);
    blob(content, kNull);
    usize rows = 0;
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("without_null\t", 0) != 0) continue;
        std::vector<std::string> column;
        for (usize at = 0, next; at <= line.size(); at = next + 1) {
            next = std::min(line.find('\t', at), line.size());
            column.push_back(line.substr(at, next - at));
        }
        u32 with[2], without[2];
        for (const bool present : {true, false}) {
            algorithm(content + 2 * ps, column[2].c_str(), present ? kNull : Bytes{});
            algorithm(key, column[2].c_str(), present ? kNull : Bytes{});
            u32* const to = present ? with : without;
            to[0] = length(1, content);
            to[1] = length(8, key);
        }
        EXPECT_EQ(hex(with[0] - without[0]) + "\t" + hex(with[1] - without[1]), column[3] + "\t" + column[4]) << column[2];
        ++rows;
    }
    EXPECT_GT(rows, 100u);
    for (const char* oid : {"1.2.840.10045.4.3.2", "1.2.840.10045.2.1", "1.3.101.112", "1.2.3"}) {
        const GuestAddr alg = api.alloc(3 * ps);
        algorithm(alg, oid);
        check("algorithm", oid, 74, alg);
    }
}

TEST_P(EncodeSigned, BitStringsAndTimes) {
    // X509_BITS_WITHOUT_TRAILING_ZEROES with more unused bits than a byte has
    // gives results on Windows that follow no rule (and differ between x64 and
    // x86 for 23); those rows are not compared.
    for (const u32 unused : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 16u, 23u}) {
        const std::string name{static_cast<char>('0' + unused / 10), static_cast<char>('0' + unused % 10)};
        const GuestAddr full = api.alloc(3 * ps), half = api.alloc(3 * ps), key = api.alloc(6 * ps);
        bits(full, {0xff, 0xff}, unused);
        bits(half, {0xff, 0x00}, unused);
        algorithm(key, "1.2.3");
        bits(key + 3 * ps, {0xff, 0xff}, unused);
        check("bits", name, 26, full);
        check("bits_half", name, 26, half);
        check("bits_key", name, 8, key);
        if (unused <= 8) {
            check("bits", name, 51, full);
            check("bits_half", name, 51, half);
        }
    }
    const u64 times[] = {0, 0x7fffffffffffffffull, 0x8000000000000000ull, day(10000, 1, 1, 0, 0, 0)};
    for (u32 k = 0; k < 4; ++k) {
        const GuestAddr at = api.alloc(8);
        time(at, times[k]);
        check("time", std::string(1, static_cast<char>('0' + k)), 17, at);
        check("time", std::string(1, static_cast<char>('0' + k)), 30, at);
    }
    expect_all_seen({"bits_key", "time"});
}

TEST_P(EncodeSigned, BuffersAndAllocation) {
    const Info i = base();
    const GuestAddr size = api.alloc(4), out = api.alloc(512);
    // "room" rows: too small is ERROR_MORE_DATA with the size needed.
    for (const u32 room : {0u, 1u, 0x64u, 0x65u, 0x200u}) {
        for (const bool ex : {false, true}) {
            api.write_u32(size, room);
            const u64 ok = ex ? api.call("CryptEncodeObjectEx", {1, 2, i.at, 0, 0, out, size})
                              : api.call("CryptEncodeObject", {1, 2, i.at, out, size});
            EXPECT_EQ(ok, room >= 0x65 ? 1u : 0u);
            EXPECT_EQ(get_last_error(), room >= 0x65 ? 0u : 0xeau);
            EXPECT_EQ(api.u32_at(size), 0x65u);
        }
    }
    // "alloc" and "alloc_bad" rows.
    const GuestAddr result = api.alloc(8);
    EXPECT_EQ(api.call("CryptEncodeObjectEx", {1, 2, i.at, kAlloc, 0, result, size}), 1u);
    EXPECT_EQ(api.u32_at(size), 0x65u);
    EXPECT_NE(api.ptr_at(result), 0u);
    text(i.signature(), "zz");
    api.write_ptr(result, 0x55);
    EXPECT_EQ(api.call("CryptEncodeObjectEx", {1, 2, i.at, kAlloc, 0, result, size}), 0u);
    EXPECT_EQ(get_last_error(), 0x80093109u);
    EXPECT_EQ(api.u32_at(size), 0u);
    EXPECT_EQ(api.ptr_at(result), 0u);

    // "para" rows: pfnAlloc is asked for the size, pfnFree never; a cbSize that
    // does not cover pfnAlloc means LocalAlloc.
    const GuestAddr octets = api.alloc(2 * ps), para = api.alloc(3 * ps), block = api.alloc(16);
    blob(octets, kValue);
    std::vector<u64> asked;
    GuestAddr answer = block;
    api.manager().set_guest_function_caller([&](u64 function, const u64* arguments, u32 count) -> u64 {
        EXPECT_EQ(function, 0x1234u);
        EXPECT_EQ(count, 1u);
        asked.push_back(arguments[0]);
        if (answer == 0) set_last_error(0x77);
        return answer;
    });
    const auto allocate = [&](u32 cb_size) {
        api.write_u32(para, cb_size);
        api.write_ptr(para + ps, 0x1234);
        api.write_ptr(result, 0x55);
        api.write_u32(size, 0x99);
        set_last_error(0xdead);
        return api.call("CryptEncodeObjectEx", {1, 25, octets, kAlloc, para, result, size});
    };
    EXPECT_EQ(allocate(3 * ps), 1u);
    EXPECT_EQ(get_last_error(), 0u);
    EXPECT_EQ(asked, std::vector<u64>{5});
    EXPECT_EQ(api.ptr_at(result), block);
    EXPECT_EQ(bytes_hex(api.bytes_at(block, 5)), "0403040109");
    answer = 0;
    EXPECT_EQ(allocate(3 * ps), 0u);
    EXPECT_EQ(get_last_error(), 0x77u);
    EXPECT_EQ(api.u32_at(size), 5u);
    EXPECT_EQ(api.ptr_at(result), 0u);
    asked.clear();
    for (const u32 cb_size : {0u, 4u}) EXPECT_EQ(allocate(cb_size), 1u);
    EXPECT_TRUE(asked.empty());
}

INSTANTIATE_TEST_SUITE_P(Bitness, EncodeSigned, testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace
