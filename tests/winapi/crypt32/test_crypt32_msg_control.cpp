// SPDX-License-Identifier: LGPL-2.1-only
#include "crypt32_api_harness.hpp"
#include <winapi/system/crypt32/crypt_msg_control_contract.hpp>
#include <winapi/system/crypt32/guest_block.hpp>
#include <winapi/system/crypt32/x509_parse.hpp>
#include <capsule/vfs/host_filesystem.hpp>
#include <capsule/vfs/vfs.hpp>
#include <filesystem>
#include <sstream>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::test;
using namespace vitreo::winapi::crypt32;

namespace {

std::vector<std::string> recording(bool is64, const char* probe = "crypt_msg_control_probe") {
    const auto root = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path().parent_path();
    std::ifstream input(root / "tests/oracle_data" /
        (std::string(probe) + (is64 ? ".expected" : ".x86.expected")));
    EXPECT_TRUE(input.good());
    std::vector<std::string> rows;
    for (std::string line; std::getline(input, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        rows.push_back(line);
    }
    return rows;
}

std::vector<std::string> replay(bool is64) {
    capsule::Vfs vfs;
    EXPECT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(
        std::filesystem::path(__FILE__).parent_path() / "fixtures")).is_ok());
    CryptApi api(is64);
    api.manager().set_vfs(&vfs);
    const MessageControlLayout layout(is64);
    const CertLayout cert(is64);
    const u32 ps = api.ptr_size();
    const auto* entry = api.find("CryptMsgControl");
    EXPECT_NE(entry, nullptr);
    if (entry == nullptr) return {};
    EXPECT_EQ(entry->stdcall_bytes, 16u);
    std::vector<std::string> rows{
        "bits\t" + hex(ps * 8),
        "layout\t" + hex(layout.size) + "\t" + hex(layout.provider) + "\t" +
            hex(layout.index) + "\t" + hex(layout.type) + "\t" + hex(layout.signer)
    };
    std::string controls = "controls";
    for (const auto type : kMessageControls) controls += "\t" + hex(static_cast<u32>(type));
    rows.push_back(controls);
    rows.push_back("signer-types\t" + hex(static_cast<u32>(MessageSignerType::PublicKey)) + "\t" +
        hex(static_cast<u32>(MessageSignerType::Certificate)) + "\t" +
        hex(static_cast<u32>(MessageSignerType::Chain)) + "\t" +
        hex(static_cast<u32>(MessageSignerType::Null)));
    rows.push_back("chain-layout\t" + hex(layout.chain_count) + "\t" + hex(layout.chain_array) +
        "\t" + hex(layout.element_count) + "\t" + hex(layout.element_array) + "\t" + hex(ps));
    rows.push_back("errors\t" + hex(kMsgControlType) + "\t" + hex(kMsgInvalidType) + "\t" +
        hex(kMsgSignerNotFound) + "\t" + hex(kMsgInvalidIndex) + "\t" + hex(kMsgHashValue) +
        "\t" + hex(kMsgUnknownAlgorithm) + "\t" + hex(kMsgBadSignature) + "\t" +
        hex(kMsgInvalidArgument));
    rows.push_back("export CryptMsgControl\t" + hex(entry->ordinal));

    const std::pair<const char*, const char16_t*> fixtures[] = {
        {"signed", u"C:\\cab\\cab_signed.cab"}, {"badsig", u"C:\\pe\\crypt_wvt_badsig.exe"},
        {"badmd", u"C:\\pe\\crypt_wvt_badmd.exe"}
    };
    for (const auto& [label, file] : fixtures) {
        const GuestAddr outputs = api.alloc(3 * ps);
        const auto ok = api.call("CryptQueryObject", {1, api.put_wstring(file), 0x400, 2, 0,
            0, 0, 0, outputs, outputs + ps, 0});
        EXPECT_EQ(ok, 1u);
        if (!ok) return rows;
        const u64 store = api.ptr_at(outputs), msg = api.ptr_at(outputs + ps);
        EXPECT_EQ(api.call("CryptMsgGetAndVerifySigner", {msg, 0, 0, 2, outputs + 2 * ps, 0}), 1u);
        const GuestAddr signer = api.ptr_at(outputs + 2 * ps);
        const GuestAddr info = api.ptr_at(signer + 3 * ps);
        rows.push_back(std::string("fixture ") + label);
        auto control = [&](const char* name, u32 flags, u32 type, GuestAddr para) {
            set_last_error(0xdead);
            const auto result = api.call("CryptMsgControl", {msg, flags, type, para});
            rows.push_back(std::string(name) + "\t" + hex(result) + "\t" + hex(get_last_error()));
        };
        const auto original = api.bytes_at(info, cert.info_size);
        control("verify", 0, 1, info);
        control("verify-flags1", 1, 1, info);
        control("verify-flags-all", ~0u, 1, info);
        const GuestAddr copy = api.put(original.data(), original.size());
        const u8 serial = 0x7f;
        api.write_u32(copy + cert.serial, 1);
        api.write_ptr(copy + cert.serial + ps, api.put(&serial, 1));
        control("wrong-signer", 0, 1, copy);
        EXPECT_TRUE(api.memory().write_bytes(copy, original.data(), original.size()).is_ok());
        const std::vector<u8> zero_key(6 * ps);
        EXPECT_TRUE(api.memory().write_bytes(copy + cert.spki, zero_key.data(), zero_key.size()).is_ok());
        control("verify-no-key", 0, 1, copy);
        control("verify-hash", 0, 5, 0);
        control("unknown0", 0, 0, 0);
        control("unknown3", 0, 3, 0);
        control("unknown4", 0, 4, 0);
        control("unknown-max", ~0u, ~0u, 0);

        const GuestAddr ex = api.alloc(layout.size);
        api.write_u32(ex, layout.size);
        api.write_u32(ex + layout.type, 2);
        api.write_ptr(ex + layout.signer, signer);
        control("ex-cert", 0, 19, ex);
        control("ex-flags-all", ~0u, 19, ex);
        api.write_ptr(ex + layout.provider, 0x1234);
        control("ex-provider", 0, 19, ex);
        api.write_ptr(ex + layout.provider, 0);
        api.write_u32(ex + layout.index, 1);
        control("ex-bad-index", 0, 19, ex);
        api.write_u32(ex + layout.index, 0);
        api.write_u32(ex, 0);
        control("ex-size-zero", 0, 19, ex);
        api.write_u32(ex, layout.size - 1);
        control("ex-size-short", 0, 19, ex);
        api.write_u32(ex, layout.size + 8);
        control("ex-size-long", 0, 19, ex);
        api.write_u32(ex, layout.size);
        api.write_u32(ex + layout.type, 1);
        api.write_ptr(ex + layout.signer, info + cert.spki);
        control("ex-key", 0, 19, ex);
        api.write_ptr(ex + layout.signer, copy + cert.spki);
        control("ex-empty-key", 0, 19, ex);
        api.write_u32(ex + layout.type, 4);
        api.write_ptr(ex + layout.signer, 0);
        control("ex-null-signer", 0, 19, ex);
        api.write_u32(ex + layout.type, 0x1234);
        control("ex-unknown-signer-type", 0, 19, ex);

        const GuestAddr chain = api.alloc(64), simple = api.alloc(64);
        const GuestAddr chains = api.alloc(ps), elements = api.alloc(ps), element = api.alloc(2 * ps);
        api.write_u32(chain + layout.chain_count, 1);
        api.write_ptr(chain + layout.chain_array, chains);
        api.write_ptr(chains, simple);
        api.write_u32(simple + layout.element_count, 1);
        api.write_ptr(simple + layout.element_array, elements);
        api.write_ptr(elements, element);
        api.write_ptr(element + ps, signer);
        api.write_u32(ex + layout.type, 3);
        api.write_ptr(ex + layout.signer, chain);
        control("ex-chain", 0, 19, ex);
        EXPECT_EQ(api.bytes_at(info, cert.info_size), original);

        for (const auto type : kMessageControls) {
            if (type == MessageControl::VerifySignature || type == MessageControl::VerifyHash ||
                type == MessageControl::VerifySignatureEx) continue;
            set_last_error(0xdead);
            EXPECT_EQ(api.call("CryptMsgControl", {msg, ~0u, static_cast<u32>(type), 0}), 0u);
            EXPECT_EQ(get_last_error(), error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        }
        EXPECT_EQ(api.call("CertFreeCertificateContext", {signer}), 1u);
        EXPECT_EQ(api.call("CryptMsgClose", {msg}), 1u);
        EXPECT_EQ(api.call("CertCloseStore", {store, 0}), 1u);
    }
    return rows;
}

TEST(Crypt32MessageControl, WindowsX64Contract) {
    EXPECT_EQ(replay(true), recording(true));
}

TEST(Crypt32MessageControl, WindowsX86Contract) {
    EXPECT_EQ(replay(false), recording(false));
}

std::vector<std::string> replay_blob(bool is64) {
    std::ifstream file(std::filesystem::path(__FILE__).parent_path() /
        "fixtures/pe/crypt_wvt_badsig.exe", std::ios::binary);
    EXPECT_TRUE(file.good());
    const std::vector<u8> image((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto located = authenticode::locate_pe_signature(image);
    EXPECT_TRUE(located.is_ok());
    if (located.is_err()) return {};
    CryptApi api(is64);
    const u32 ps = api.ptr_size();
    const auto& pkcs7 = located.value().pkcs7;
    const GuestAddr blob = api.put_blob(api.put(pkcs7.data(), pkcs7.size()),
                                        static_cast<u32>(pkcs7.size()));
    std::vector<std::string> rows{"bits\t" + hex(ps * 8), "constants\t2\t100\t8\t1"};
    auto query = [&](const char* label, u32 object_type, u32 content, u32 format, u32 flags, u32 outputs) {
        const GuestAddr out = api.alloc(6 * ps);
        api.write_u32(out, 0xaaaa);
        api.write_u32(out + ps, 0xbbbb);
        api.write_u32(out + 2 * ps, 0xcccc);
        for (u32 i = 3; i < 6; ++i) api.write_ptr(out + i * ps, 1);
        set_last_error(0xdead);
        const auto ok = api.call("CryptQueryObject", {object_type, blob, content, format, flags,
            outputs & 1 ? out : 0, outputs & 1 ? out + ps : 0, outputs & 1 ? out + 2 * ps : 0,
            outputs & 2 ? out + 3 * ps : 0, outputs & 4 ? out + 4 * ps : 0,
            outputs & 8 ? out + 5 * ps : 0});
        const u32 error = get_last_error();
        const u64 store = api.ptr_at(out + 3 * ps), msg = api.ptr_at(out + 4 * ps);
        rows.push_back(std::string(label) + "\t" + hex(ok) + "\t" + hex(error) + "\t" +
            hex(api.u32_at(out)) + "\t" + hex(api.u32_at(out + ps)) + "\t" +
            hex(api.u32_at(out + 2 * ps)) + "\t" + hex(store != 0 && store != 1) + "\t" +
            hex(msg != 0 && msg != 1) + "\t" + hex(api.ptr_at(out + 5 * ps) == 0));
        if (ok && (outputs & 4) && msg) {
            const GuestAddr count = api.alloc(4), size = api.alloc(4);
            api.write_u32(size, 4);
            EXPECT_EQ(api.call("CryptMsgGetParam", {msg, 5, 0, count, size}), 1u);
            rows.push_back("signers\t" + hex(api.u32_at(count)));
            EXPECT_EQ(api.call("CryptMsgClose", {msg}), 1u);
        }
        if (ok && (outputs & 2) && store) EXPECT_EQ(api.call("CertCloseStore", {store, 0}), 1u);
    };
    query("signed", 2, 0x100, 2, 0, 15);
    query("all", 2, 0x3ffe, 0xe, 0, 15);
    query("flags1", 2, 0x100, 2, 1, 15);
    query("flags-all", 2, 0x100, 2, ~0u, 15);
    query("no-outputs", 2, 0x100, 2, 0, 0);
    query("store-only", 2, 0x100, 2, 0, 2);
    query("message-only", 2, 0x100, 2, 0, 4);
    query("embed", 2, 0x400, 2, 0, 15);
    query("certificate", 2, 2, 2, 0, 15);
    query("content-zero", 2, 0, 2, 0, 15);
    query("format-zero", 2, 0x100, 0, 0, 15);
    query("base64-format", 2, 0x100, 4, 0, 15);
    query("invalid-object", 3, 0x100, 2, 0, 15);
    api.write_u32(blob, 0);
    query("empty", 2, 0x100, 2, 0, 15);
    const u8 invalid[] = {0x30, 0};
    api.write_u32(blob, sizeof(invalid));
    api.write_ptr(blob + ps, api.put(invalid, sizeof(invalid)));
    query("bad-der", 2, 0x100, 2, 0, 15);
    return rows;
}

TEST(Crypt32MessageControl, WindowsX64BlobQuery) {
    EXPECT_EQ(replay_blob(true), recording(true, "crypt_query_blob_probe"));
}

TEST(Crypt32MessageControl, WindowsX86BlobQuery) {
    EXPECT_EQ(replay_blob(false), recording(false, "crypt_query_blob_probe"));
}

std::vector<std::string> replay_indirect_data(bool is64) {
    CryptApi api(is64);
    const u32 ps = api.ptr_size();
    const auto expected = recording(is64, "crypt_spc_indirect_probe");
    const std::string oid(x509::kSpcIndirectDataOid);
    std::vector<std::string> rows{
        "bits\t" + hex(ps * 8),
        "layout\t" + hex(8 * ps) + "\t" + hex(3 * ps) + "\t" + hex(6 * ps) +
            "\t" + hex(3 * ps),
        "flags\t8000\t1\t4",
        "type\t" + oid
    };
    auto encoded = [&](const char* label) {
        std::vector<u8> bytes;
        const std::string prefix = std::string(label) + "\t";
        for (const auto& row : expected) {
            if (!row.starts_with(prefix)) continue;
            rows.push_back(row);
            std::istringstream input(row.substr(prefix.size()));
            for (std::string value; input >> value;) {
                bytes.push_back(static_cast<u8>(std::stoul(value, nullptr, 16)));
            }
            break;
        }
        EXPECT_FALSE(bytes.empty());
        return bytes;
    };
    auto decode = [&](const char* label, u32 encoding, const std::vector<u8>& bytes,
                      u32 length, u32 flags, int output_mode) {
        const GuestAddr input = api.put(bytes.data(), bytes.size());
        const GuestAddr output = api.alloc(1024);
        const GuestAddr size = api.alloc(4);
        api.write_u32(size, output_mode == 2 ? 1 : 1024);
        set_last_error(0xdead);
        const auto ok = api.call("CryptDecodeObjectEx", {encoding, api.put_string(oid),
            input, length, flags, 0, output_mode == 0 ? 0 : output, size});
        rows.push_back(std::string(label) + "\t" + hex(ok) + "\t" + hex(get_last_error()) +
                       "\t" + hex(api.u32_at(size)));
        if (!ok || output_mode == 0) return;
        const GuestAddr result = (flags & 0x8000) != 0 ? api.ptr_at(output) : output;
        const auto blob = [&](GuestAddr at) {
            const u32 count = api.u32_at(at);
            std::string text = hex(count);
            for (const u8 value : api.bytes_at(api.ptr_at(at + ps), count)) {
                text += "\t" + hex(value);
            }
            return text;
        };
        rows.push_back("data\t" + api.cstring_at(api.ptr_at(result)) + "\t" +
                       blob(result + ps));
        rows.push_back("algorithm\t" + api.cstring_at(api.ptr_at(result + 3 * ps)) +
                       "\t" + blob(result + 4 * ps));
        rows.push_back("digest\t" + blob(result + 6 * ps));
        std::string references = "references";
        for (const u32 offset : {ps, 4 * ps, 6 * ps}) {
            const GuestAddr pointer = api.ptr_at(result + offset + ps);
            references += "\t" + hex(api.u32_at(result + offset) != 0 &&
                                      pointer >= input && pointer < input + length);
        }
        rows.push_back(references);
    };
    auto bytes = encoded("der");
    const u32 length = static_cast<u32>(bytes.size());
    decode("size", 1, bytes, length, 0, 0);
    decode("decode", 1, bytes, length, 0, 1);
    decode("short", 1, bytes, length, 0, 2);
    decode("allocate", 1, bytes, length, 0x8000, 1);
    decode("nocopy", 1, bytes, length, 1, 1);
    decode("nocopy-allocate", 1, bytes, length, 0x8001, 1);
    decode("share", 1, bytes, length, 4, 1);
    decode("flags-all", 1, bytes, length, ~0x8000u, 1);
    decode("pkcs7", 0x10000, bytes, length, 0, 1);
    decode("combined", 0x10001, bytes, length, 0, 1);
    decode("encoding-zero", 0, bytes, length, 0, 1);
    decode("empty", 1, bytes, 0, 0, 1);
    decode("truncated", 1, bytes, length - 1, 0, 1);
    decode("empty-sequence", 1, {0x30, 0}, 2, 0, 1);
    bytes[0] = 0x31;
    decode("bad-tag", 1, bytes, length, 0, 1);
    bytes[0] = 0x30;
    bytes.push_back(0xff);
    decode("trailing-byte", 1, bytes, length + 1, 0, 1);
    bytes = encoded("der-empty");
    decode("optional-empty", 1, bytes, static_cast<u32>(bytes.size()), 0, 1);
    decode("optional-empty-nocopy", 1, bytes, static_cast<u32>(bytes.size()), 1, 1);
    return rows;
}

TEST(Crypt32MessageControl, WindowsX64IndirectData) {
    EXPECT_EQ(replay_indirect_data(true), recording(true, "crypt_spc_indirect_probe"));
}

TEST(Crypt32MessageControl, WindowsX86IndirectData) {
    EXPECT_EQ(replay_indirect_data(false), recording(false, "crypt_spc_indirect_probe"));
}

} // namespace
