// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_crypt32_cert_functions.cpp
/// @brief The certificate functions a TLS client calls on a peer certificate,
///        replayed against Windows' output of
///        tools/oracle_probe/crypt_cert_functions_probe.c
///        (tests/oracle_data/crypt_cert_functions_probe{,.x86}.expected).

#include "../../oracle_data/crypt_chain_certs.h"
#include "crypt32_api_harness.hpp"
#include "crypt_decode_inputs.h"

#include <winapi/system/crypt32/guest_block.hpp>

#include <cstdio>
#include <filesystem>
#include <map>
#include <sstream>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::test;

namespace {

constexpr u32 kX509 = 0x1;
constexpr u32 kPkcs7 = 0x10000;
constexpr u32 kDead = 0xdead;

/// The probe's rows by their label and arguments; the rest of a row is what
/// Windows answered.
class Expected {
public:
    Expected(bool is64, const std::string& kind, usize key_columns) {
        std::ifstream in(std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "oracle_data" /
                         (is64 ? "crypt_cert_functions_probe.expected" : "crypt_cert_functions_probe.x86.expected"));
        EXPECT_TRUE(in.good());
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind(kind + "\t", 0) != 0) continue;
            usize at = 0;
            for (usize i = 0; i < key_columns && at != std::string::npos; ++i) at = line.find('\t', at + (i ? 1 : 0));
            if (at != std::string::npos) m_rows[line.substr(0, at)] = line.substr(at + 1);
        }
        EXPECT_FALSE(m_rows.empty()) << kind;
    }
    void check(const std::string& key, const std::string& actual) {
        ++m_checked;
        const auto row = m_rows.find(key);
        ASSERT_NE(row, m_rows.end()) << key;
        EXPECT_EQ(actual, row->second) << key;
    }
    [[nodiscard]] const std::map<std::string, std::string>& rows() const { return m_rows; }

private:
    std::map<std::string, std::string> m_rows;
    usize m_checked{0};
};

std::string joined(std::initializer_list<std::string> parts) {
    std::string out;
    for (const auto& part : parts) out += (out.empty() ? "" : "\t") + part;
    return out;
}

class CertFunctions : public testing::TestWithParam<bool> {
protected:
    CryptApi api{GetParam()};

    std::string result(u64 value) { return hex(value) + "\t" + hex(get_last_error()) + "\t"; }
    GuestAddr put_der(std::span<const u8> der) { return api.put(der.data(), der.size()); }
    GuestAddr store_of(GuestAddr context) {
        return static_cast<GuestAddr>(api.ptr_at(context + 4 * api.ptr_size()));
    }
    /// The probe's dump(): pointers into the structure as [offset], pointers
    /// into the input as <offset>, everything else as it is.
    std::string dump(GuestAddr base, u32 size, GuestAddr input, u32 input_size) {
        std::string out;
        const u32 ps = api.ptr_size();
        u32 i = 0;
        for (; i + ps <= size; i += ps) {
            const u64 v = api.ptr_at(base + i);
            if (v >= base && v < base + size) out += "[" + hex(v - base) + "] ";
            else if (input_size != 0 && v >= input && v < input + input_size + 1) out += "<" + hex(v - input) + "> ";
            else out += bytes_hex(api.bytes_at(base + i, ps)) + " ";
        }
        return out + bytes_hex(api.bytes_at(base + i, size - i));
    }
};

/// Windows leaves the padding of the caller's buffer alone where Vitreo writes
/// zeros, and an empty array's pointer is one past the structure. Compare what
/// the structure means: pointers, and the bytes Windows wrote.
void expect_same_structure(const std::string& windows, const std::string& vitreo, const std::string& what) {
    std::istringstream a(windows), b(vitreo);
    std::string x, y;
    for (u32 word = 0;; ++word) {
        const bool more = static_cast<bool>(a >> x);
        ASSERT_EQ(more, static_cast<bool>(b >> y)) << what << " word " << word;
        if (!more) return;
        if (x[0] == '[' || x[0] == '<' || y[0] == '[' || y[0] == '<') {
            EXPECT_EQ(y, x) << what << " word " << word;
            continue;
        }
        ASSERT_EQ(x.size(), y.size()) << what << " word " << word;
        for (usize i = 0; i + 1 < x.size(); i += 2) {
            if (x.compare(i, 2, "cc") != 0) EXPECT_EQ(y.substr(i, 2), x.substr(i, 2)) << what << " word " << word << " " << x;
        }
    }
}

TEST_P(CertFunctions, DecodedStructuresMatchWindows) {
    Expected windows(GetParam(), "decode", 5);
    usize compared = 0;
    for (const DecodeInput& input : kDecodeInputs) {
        for (const u32 type : input.types) {
            if (type == 0) continue;
            for (const u32 flags : {0u, 1u}) {  // CRYPT_DECODE_NOCOPY_FLAG
                const std::string key = joined({"decode", input.group, input.name, hex(type), hex(flags)});
                ASSERT_TRUE(windows.rows().contains(key)) << key;
                std::vector<std::string> columns;
                std::istringstream row(windows.rows().at(key));
                for (std::string column; std::getline(row, column, '\t');) columns.push_back(column);
                columns.resize(7);
                // {ok, error, size} of the size query, then of the call, then the bytes.
                const GuestAddr der = put_der({reinterpret_cast<const u8*>(input.der), input.size});
                const GuestAddr size = api.alloc(4, 4);
                api.write_u32(size, 0x99);
                set_last_error(kDead);
                u64 ok = api.call("CryptDecodeObjectEx", {kX509 | kPkcs7, type, der, input.size, flags, 0, 0, size});
                EXPECT_EQ(joined({hex(ok), hex(get_last_error()), hex(api.u32_at(size))}),
                          joined({columns[0], columns[1], columns[2]})) << key;
                const GuestAddr out = api.alloc(0x400);
                api.write_u32(size, 0x400);
                set_last_error(kDead);
                ok = api.call("CryptDecodeObjectEx", {kX509 | kPkcs7, type, der, input.size, flags, 0, out, size});
                const u32 used = api.u32_at(size);
                EXPECT_EQ(joined({hex(ok), hex(get_last_error()), hex(used)}),
                          joined({columns[3], columns[4], columns[5]})) << key;
                if (ok != 0 && columns[3] == "1") {
                    // An empty array points one past the end, which the probe
                    // printed as the raw address.
                    if (std::string(input.name) == "empty" || std::string(input.name) == "emptyset") {
                        if (std::string(input.group) == "name" || std::string(input.group) == "alt") {
                            EXPECT_EQ(api.ptr_at(out + used - api.ptr_size()), out + used) << key;
                            continue;
                        }
                    }
                    expect_same_structure(columns[6], dump(out, used, der, input.size), key);
                }
                ++compared;
            }
        }
    }
    EXPECT_GT(compared, 200u);
}

TEST_P(CertFunctions, AnExtensionsOidNamesItsStructure) {
    Expected windows(GetParam(), "decode_oid", 2);
    const std::map<std::string, std::pair<std::string, std::string>> inputs = {
        {"2.5.29.32", {"pol", "cps"}}, {"2.5.29.1", {"akid", "issuer"}}, {"2.5.29.35", {"akid", "issuer"}},
        {"2.5.29.19", {"bc", "capath"}}, {"2.5.29.15", {"bits", "ku"}}, {"2.5.29.14", {"octets", "id"}},
        {"1.3.6.1.4.1.311.21.10", {"pol", "one"}}, {"2.5.4.3", {"value", "printable"}}, {"1.2.3.4", {"octets", "id"}}};
    for (const auto& [oid, which] : inputs) {
        for (const DecodeInput& input : kDecodeInputs) {
            if (which.first != input.group || which.second != input.name) continue;
            const std::string row = windows.rows().at("decode_oid\t" + oid);
            const GuestAddr der = put_der({reinterpret_cast<const u8*>(input.der), input.size});
            const GuestAddr size = api.alloc(4, 4), out = api.alloc(0x400);
            api.write_u32(size, 0x400);
            set_last_error(kDead);
            const u64 ok = api.call("CryptDecodeObjectEx", {kX509, api.put_string(oid), der, input.size, 0, 0, out, size});
            const std::string head = result(ok) + hex(api.u32_at(size)) + "\t";
            EXPECT_EQ(head, row.substr(0, head.size())) << oid;
            if (ok != 0) expect_same_structure(row.substr(head.size()), dump(out, api.u32_at(size), 0, 0), oid);
        }
    }
}

TEST_P(CertFunctions, TheCallersAllocatorIsCalled) {
    const u32 ps = api.ptr_size();
    const DecodeInput& input = kDecodeInputs[0];
    const GuestAddr der = put_der({reinterpret_cast<const u8*>(input.der), input.size});
    const GuestAddr block = api.alloc(0x400);
    const GuestAddr para = api.alloc(3 * ps, 8), out = api.alloc(8, 8), size = api.alloc(4, 4);
    constexpr GuestAddr kAlloc = 0x1234;
    u64 requested = 0;
    bool refuse = false;
    api.manager().set_guest_function_caller([&](GuestAddr function, const u64* args, usize count) -> u64 {
        EXPECT_EQ(function, kAlloc);
        EXPECT_EQ(count, 1u);
        requested = args[0];
        if (refuse) set_last_error(0x77);
        return refuse ? 0 : block;
    });
    const auto decode = [&](u32 cb, GuestAddr alloc) {
        requested = 0;
        api.write_u32(para, cb);
        api.write_ptr(para + ps, alloc);
        api.write_ptr(out, 0x55);
        api.write_u32(size, 0x99);
        set_last_error(kDead);
        return api.call("CryptDecodeObjectEx", {kX509, 7, der, input.size, 0x8000, para, out, size});
    };
    const u64 total = GetParam() ? 0xf0 : 0xa0;
    EXPECT_EQ(decode(3 * ps, kAlloc), 1u);
    EXPECT_EQ(requested, total);
    EXPECT_EQ(api.ptr_at(out), block);
    EXPECT_EQ(api.u32_at(size), total);
    EXPECT_EQ(api.u32_at(block), 3u);  // cRDN
    EXPECT_EQ(get_last_error(), 0u);
    // A structure too small to hold pfnAlloc, and a NULL one, mean LocalAlloc.
    for (const auto& [cb, alloc] : {std::pair<u32, GuestAddr>{0, kAlloc}, {4, kAlloc}, {3 * ps, 0}}) {
        EXPECT_EQ(decode(cb, alloc), 1u);
        EXPECT_EQ(requested, 0u);
        EXPECT_GE(api.local_size(static_cast<GuestAddr>(api.ptr_at(out))), total);
    }
    // The function's own last error is the call's.
    refuse = true;
    EXPECT_EQ(decode(3 * ps, kAlloc), 0u);
    EXPECT_EQ(get_last_error(), 0x77u);
    EXPECT_EQ(api.ptr_at(out), 0u);
    EXPECT_EQ(api.u32_at(size), 0u);
    // A malformed value is refused before anything is allocated.
    const u8 bad[] = {0x31, 0x00};
    api.write_ptr(out, 0x55);
    EXPECT_EQ(api.call("CryptDecodeObjectEx", {kX509, 7, put_der(bad), 2, 0x8000, para, out, size}), 0u);
    EXPECT_EQ(get_last_error(), 0x8009310bu);
    EXPECT_EQ(api.ptr_at(out), 0u);
}

TEST_P(CertFunctions, ANullStoreMakesAContextInNoStore) {
    Expected encoded(GetParam(), "null_encoded", 2), context_rows(GetParam(), "null_context", 2),
        stored_rows(GetParam(), "null_stored", 2), encodings(GetParam(), "null_encoding", 2);
    const u32 ps = api.ptr_size();
    const u32 size = sizeof(kProbeLeafDer);
    const GuestAddr der = put_der(kProbeLeafDer);
    const GuestAddr out = api.alloc(8, 8), n = api.alloc(4, 4);
    const u64 memory = api.call("CertOpenStore", {2, 0, 0, 0, 0});
    const GuestAddr plain = api.call("CertCreateCertificateContext", {kX509, der, size});
    ASSERT_NE(plain, 0u);
    EXPECT_NE(store_of(plain), 0u);
    ASSERT_EQ(api.call("CertAddEncodedCertificateToStore", {memory, kX509, der, size, 4, out}), 1u);
    const GuestAddr stored = static_cast<GuestAddr>(api.ptr_at(out));
    const GuestAddr name = api.put_blob(api.put_wstring(u"abc"), 8);
    ASSERT_EQ(api.call("CertSetCertificateContextProperty", {plain, 11, 0, name}), 1u);
    const auto kind = [&](GuestAddr source) {
        const u64 value = api.ptr_at(out);
        return value == 0 ? "0" : value == 0x55 ? "55" : value == source ? "2" : "1";
    };
    for (u32 disposition = 0; disposition <= 8; ++disposition) {
        api.write_ptr(out, 0x55);
        set_last_error(kDead);
        u64 ok = api.call("CertAddEncodedCertificateToStore", {0, kX509, der, size, disposition, out});
        std::string row = result(ok) + kind(0) + "\t";
        GuestAddr made = static_cast<GuestAddr>(api.ptr_at(out));
        if (ok) row += hex(store_of(made) == store_of(plain)) + "\t" + hex(api.u32_at(made + 2 * ps)) + "\t" + hex(api.u32_at(made));
        encoded.check("null_encoded\t" + hex(disposition), row);

        api.write_ptr(out, 0x55);
        set_last_error(kDead);
        ok = api.call("CertAddCertificateContextToStore", {0, plain, disposition, out});
        row = result(ok) + kind(plain) + "\t";
        made = static_cast<GuestAddr>(api.ptr_at(out));
        if (ok) {
            row += hex(store_of(made) == store_of(plain)) + "\t";
            row += hex(api.call("CertGetCertificateContextProperty", {made, 11, 0, n})) + "\t" + hex(api.u32_at(n));
        }
        context_rows.check("null_context\t" + hex(disposition), row);

        api.write_ptr(out, 0);
        set_last_error(kDead);
        ok = api.call("CertAddCertificateContextToStore", {0, stored, disposition, out});
        row = result(ok) + kind(stored) + "\t";
        made = static_cast<GuestAddr>(api.ptr_at(out));
        if (ok) row += hex(store_of(made) == memory) + "\t" + hex(store_of(made) == store_of(plain));
        stored_rows.check("null_stored\t" + hex(disposition), row);
    }
    for (const u32 encoding : {0u, 1u, 2u, 0x10000u, 0x10001u, 0x10002u}) {
        api.write_ptr(out, 0x55);
        set_last_error(kDead);
        const u64 ok = api.call("CertAddEncodedCertificateToStore", {0, encoding, der, size, 4, out});
        encodings.check("null_encoding\t" + hex(encoding), result(ok) + kind(0));
    }
    set_last_error(kDead);
    EXPECT_EQ(api.call("CertAddEncodedCertificateToStore", {0, kX509, der, size, 4, 0}), 1u);
    EXPECT_EQ(get_last_error(), 0u);
    EXPECT_EQ(api.call("CertAddEncodedCertificateToStore", {0, kX509, der, 100, 4, out}), 0u);
    EXPECT_EQ(get_last_error(), 0x80093102u);
    // Nothing is in the store they name, deleting one succeeds, and closing
    // that store changes nothing.
    EXPECT_EQ(api.call("CertEnumCertificatesInStore", {store_of(plain), 0}), 0u);
    EXPECT_EQ(get_last_error(), 0x80092004u);
    const GuestAddr copy = api.call("CertDuplicateCertificateContext", {plain});
    set_last_error(kDead);
    EXPECT_EQ(api.call("CertDeleteCertificateFromStore", {copy}), 1u);
    EXPECT_EQ(get_last_error(), kDead);
    EXPECT_EQ(api.call("CertCloseStore", {store_of(plain), 0}), 1u);
    ASSERT_NE(api.call("CertCreateCertificateContext", {kX509, der, size}), 0u);
}

TEST_P(CertFunctions, HashesByAlgorithmId) {
    Expected sizes(GetParam(), "hash_size", 3), data(GetParam(), "hash_data", 3), shorts(GetParam(), "hash_short", 3);
    const GuestAddr abc = api.put("abc", 3), out = api.alloc(80), size = api.alloc(4, 4);
    for (const auto& [key, row] : sizes.rows()) {
        u32 provider = 0, algorithm = 0;
        ASSERT_EQ(std::sscanf(key.c_str(), "hash_size\t%x\t%x", &provider, &algorithm), 2);
        if (provider != 0) continue;  // provider rows: the probe itself, run under Vitreo
        const std::string suffix = "\t0\t" + hex(algorithm);
        api.write_u32(size, 0x99);
        set_last_error(kDead);
        u64 ok = api.call("CryptHashCertificate", {0, algorithm, 0, abc, 3, 0, size});
        // MD2 was the first row of the probe that loaded a provider, which
        // cleared the last error that once.
        if (algorithm != 0x8001) sizes.check("hash_size" + suffix, result(ok) + hex(api.u32_at(size)));
        for (const auto& [rows, label, capacity] : {std::tuple{&data, "hash_data", 80u}, {&shorts, "hash_short", 5u}}) {
            for (u32 i = 0; i < 80; ++i) ASSERT_TRUE(api.memory().write_u8(out + i, 0xcc).is_ok());
            api.write_u32(size, capacity);
            set_last_error(kDead);
            ok = api.call("CryptHashCertificate", {0, algorithm, 0, abc, 3, out, size});
            const u32 used = api.u32_at(size);
            const bool filled = ok != 0 && capacity == 80u;
            rows->check(label + suffix, result(ok) + hex(used) + "\t" + bytes_hex(api.bytes_at(out, filled ? used : 4)));
        }
    }
    api.write_u32(size, 80);
    EXPECT_EQ(api.call("CryptHashCertificate", {0x7777, 0x8004, 0, abc, 3, out, size}), 0u);
    EXPECT_EQ(api.u32_at(size), 0u);
}

TEST_P(CertFunctions, PublicKeyLengths) {
    Expected windows(GetParam(), "keylen", 3);
    const u32 ps = api.ptr_size();
    const auto check = [&](const char* name, std::span<const u8> der) {
        const GuestAddr context = api.call("CertCreateCertificateContext", {kX509, put_der(der), der.size()});
        ASSERT_NE(context, 0u);
        const GuestAddr info = static_cast<GuestAddr>(api.ptr_at(context + 3 * ps));
        const crypt32::CertLayout layout(GetParam());
        for (const u32 encoding : {0u, 1u, 2u, 0x10000u, 0x10001u}) {
            set_last_error(kDead);
            const u64 bits = api.call("CertGetPublicKeyLength", {encoding, info + layout.spki});
            windows.check(joined({"keylen", name, hex(encoding)}), result(bits));
        }
    };
    check("rsa", kProbeLeafDer);
    check("ec", kProbeEcDer);

    Expected infos(GetParam(), "keyinfo", 2);
    const std::vector<u8> rsa = {0x30, 0x0b, 2, 4, 0, 0xc1, 2, 3, 2, 3, 1, 0, 1}, null = {5, 0},
                          p256 = {6, 8, 0x2a, 0x86, 0x48, 0xce, 0x3d, 3, 1, 7}, p384 = {6, 5, 0x2b, 0x81, 4, 0, 0x22},
                          p521 = {6, 5, 0x2b, 0x81, 4, 0, 0x23}, k256 = {6, 5, 0x2b, 0x81, 4, 0, 0x0a};
    std::vector<u8> point(133);
    point[0] = 4;
    const auto info = [&](const char* name, const char* oid, const std::vector<u8>& parameters, std::span<const u8> key) {
        const GuestAddr at = api.alloc(6 * ps, 8);
        api.write_ptr(at, api.put_string(oid));
        api.write_u32(at + ps, static_cast<u32>(parameters.size()));
        api.write_ptr(at + 2 * ps, put_der(parameters));
        api.write_u32(at + 3 * ps, static_cast<u32>(key.size()));
        api.write_ptr(at + 4 * ps, put_der(key));
        set_last_error(kDead);
        const u64 bits = api.call("CertGetPublicKeyLength", {kX509, at});
        infos.check(joined({"keyinfo", name}), result(bits));
    };
    const char* kRsa = "1.2.840.113549.1.1.1";
    const char* kEc = "1.2.840.10045.2.1";
    const std::span<const u8> points(point);
    info("rsa24", kRsa, null, rsa);
    info("rsa_noparams", kRsa, {}, rsa);
    info("rsa_bad", kRsa, null, points.first(4));
    info("rsa_empty", kRsa, null, {});
    info("rsa_pss", "1.2.840.113549.1.1.10", {}, rsa);
    info("ec256", kEc, p256, points.first(65));
    info("ec384", kEc, p384, points.first(97));
    info("ec521", kEc, p521, points);
    info("ec256k", kEc, k256, points.first(65));
    info("ec_noparams", kEc, {}, points.first(65));
    info("ed25519", "1.3.101.112", {}, points.first(32));
    info("unknown", "1.2.3.4", {}, points.first(32));
}

TEST_P(CertFunctions, NameValuesAsText) {
    const std::string wide("a\0\xe4\0\xac\x20", 6);
    const std::map<std::string, std::string> values = {
        {"ab", "ab"}, {"wide", wide}, {"empty", ""}, {"null", ""}, {"nulend", std::string("ab\0c", 4)},
        {"latin", "caf\xe9"}, {"der", "\x02\x01\x05"}, {"odd", std::string("a\0b", 3)}};
    for (const bool unicode : {false, true}) {
        Expected windows(GetParam(), unicode ? "rdnW" : "rdnA", 4);
        for (const auto& [key, row] : windows.rows()) {
            u32 type = 0, capacity = 0;
            char name[16] = {};
            ASSERT_EQ(std::sscanf(key.c_str() + 5, "%x\t%15s\t%x", &type, name, &capacity), 3) << key;
            std::string value = values.at(name);
            if (type == 0x2000000d) value.resize(4);  // the probe's L"a\x00e4"
            const GuestAddr blob = api.put_blob(api.put(value.data(), value.size()), static_cast<u32>(value.size()));
            const GuestAddr out = api.alloc(128);
            for (u32 i = 0; i < 128; ++i) ASSERT_TRUE(api.memory().write_u8(out + i, 0xcc).is_ok());
            set_last_error(kDead);
            const u64 n = api.call(unicode ? "CertRDNValueToStrW" : "CertRDNValueToStrA",
                                   {type, blob, capacity != 0 ? out : 0, capacity});
            std::string actual = result(n);
            const usize shown = unicode ? std::min<usize>(2 * n + 2, 40) : std::min<usize>(n + 1, 40);
            if (capacity != 0) actual += bytes_hex(api.bytes_at(out, shown));
            windows.check(key, actual);
        }
    }
}

TEST_P(CertFunctions, SerializedElementsRoundTrip) {
    Expected windows(GetParam(), "unser", 3), dispositions(GetParam(), "unser_disp", 2);
    const u32 ps = api.ptr_size();
    const u64 memory = api.call("CertOpenStore", {2, 0, 0, 0, 0});
    const GuestAddr plain = api.call("CertCreateCertificateContext", {kX509, put_der(kProbeLeafDer), sizeof(kProbeLeafDer)});
    ASSERT_EQ(api.call("CertSetCertificateContextProperty", {plain, 11, 0, api.put_blob(api.put_wstring(u"abc"), 8)}), 1u);
    const GuestAddr element = api.alloc(4096), size = api.alloc(4, 4), type = api.alloc(4, 4), out = api.alloc(8, 8);
    set_last_error(kDead);
    EXPECT_EQ(api.call("CertSerializeCertificateStoreElement", {plain, 0, 0, size}), 1u);
    EXPECT_EQ(api.u32_at(size), 0x3a5u);
    api.write_u32(size, 10);
    EXPECT_EQ(api.call("CertSerializeCertificateStoreElement", {plain, 0, element, size}), 0u);
    EXPECT_EQ(get_last_error(), 234u);
    EXPECT_EQ(api.u32_at(size), 0x3a5u);
    api.write_u32(size, 4096);
    set_last_error(kDead);
    EXPECT_EQ(api.call("CertSerializeCertificateStoreElement", {plain, 0, element, size}), 1u);
    EXPECT_EQ(get_last_error(), kDead);
    EXPECT_EQ(api.u32_at(element), 11u);
    EXPECT_EQ(api.u32_at(element + 8), 8u);
    EXPECT_EQ(api.u32_at(element + 20), 32u);
    EXPECT_EQ(api.u32_at(element + 28), sizeof(kProbeLeafDer));
    const u32 bytes = api.u32_at(size);
    const auto add = [&](u64 store, u32 cb, u32 disposition, u32 kinds) {
        api.write_ptr(out, 0x55);
        api.write_u32(type, 0x66);
        set_last_error(kDead);
        return api.call("CertAddSerializedElementToStore", {store, element, cb, disposition, 0, kinds, type, out});
    };
    for (const bool in_memory : {false, true}) {
        for (const u32 kinds : {0u, 2u, 4u, ~0u}) {
            const u64 ok = add(in_memory ? memory : 0, bytes, 4, kinds);
            std::string row = result(ok) + hex(api.u32_at(type)) + "\t" + (api.ptr_at(out) == 0 ? "0" : "1") + "\t";
            if (ok) {
                const GuestAddr made = static_cast<GuestAddr>(api.ptr_at(out)), n = api.alloc(4, 4);
                row += hex(api.call("CertGetCertificateContextProperty", {made, 11, 0, n})) + "\t" + hex(api.u32_at(n)) + "\t";
                row += hex(api.u32_at(made + 2 * ps));
            }
            windows.check(joined({"unser", in_memory ? "1" : "0", hex(kinds)}), row);
        }
    }
    for (u32 disposition = 0; disposition <= 8; ++disposition) {
        const u64 ok = add(memory, bytes, disposition, ~0u);
        dispositions.check("unser_disp\t" + hex(disposition),
                           result(ok) + hex(api.u32_at(type)) + "\t" + hex(api.ptr_at(out) != 0));
    }
    for (const u32 cut : {0u, 4u, 12u, bytes - 1}) {
        EXPECT_EQ(add(memory, cut, 4, ~0u), 0u) << cut;
        EXPECT_EQ(get_last_error(), 0x44cu) << cut;
        EXPECT_EQ(api.u32_at(type), 0u);
        EXPECT_EQ(api.ptr_at(out), 0u);
    }
    EXPECT_EQ(api.call("CertAddSerializedElementToStore", {memory, element, bytes, 4, 0, ~0u, 0, 0}), 1u);
}

INSTANTIATE_TEST_SUITE_P(BothWidths, CertFunctions, testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace
