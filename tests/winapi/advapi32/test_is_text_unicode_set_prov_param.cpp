/// @file test_is_text_unicode_set_prov_param.cpp
/// @brief advapi32!IsTextUnicode and advapi32!CryptSetProvParam against
///        Windows 11 (tests/oracle_data/wine_staples_misc_probe{32,64}.expected,
///        "-- IsTextUnicode" and "-- CryptSetProvParam").

#include "advapi_thunk_harness.hpp"
#include "../wine_staples_test_support.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::advapi_test;
using vitreo::wine_staples_test::OracleLines;

namespace {

class WineStaplesAdvapiTest : public AdvapiThunkHarness {
protected:
    void SetUp() override {
        AdvapiThunkHarness::SetUp();
        oracle = OracleLines::load(is64 ? "wine_staples_misc_probe64.expected"
                                        : "wine_staples_misc_probe32.expected");
        ASSERT_TRUE(oracle.loaded());
    }
    u64 primed(const char* name, std::initializer_list<u64> args) {
        set_last_error(0xDEAD);
        return call(name, args);
    }
    OracleLines oracle;
};

TEST_P(WineStaplesAdvapiTest, IsTextUnicodeMatchesWindows) {
    EXPECT_EQ(stdcall_bytes("IsTextUnicode"), 12u);
    struct Case {
        const char* line;
        std::vector<u8> bytes;
        i32 size;
        u32 flags;
        bool null_result;
    };
    std::vector<u8> hello;
    for (char16_t c : std::u16string(u"Hello, world\r\n")) {
        hello.push_back(static_cast<u8>(c));
        hello.push_back(static_cast<u8>(c >> 8));
    }
    const std::string ascii_text = "plain ascii text here";
    const std::vector<u8> ascii(ascii_text.begin(), ascii_text.end());
    const std::vector<Case> cases = {
        {"hello_null", hello, static_cast<i32>(hello.size()), 0, true},
        {"hello_all", hello, static_cast<i32>(hello.size()), 0xFFFF, false},
        {"hello_stat", hello, static_cast<i32>(hello.size()), 0x0002, false},
        {"hello_zero_flags", hello, static_cast<i32>(hello.size()), 0, false},
        {"ascii_null", ascii, static_cast<i32>(ascii.size()), 0, true},
        {"ascii_all", ascii, static_cast<i32>(ascii.size()), 0xFFFF, false},
        {"bom_sig", {0xFF, 0xFE, 'a', 0, 'b', 0}, 6, 0x0008, false},
        {"rbom_rsig", {0xFE, 0xFF, 0, 'a', 0, 'b'}, 6, 0x0080, false},
        {"one_byte_all", {'a'}, 1, 0xFFFF, false},
        {"zero_size_all", {'a'}, 0, 0xFFFF, false},
    };
    for (const Case& c : cases) {
        const GuestAddr buf = kData + 0x1000;
        (void)memory.write_bytes(buf, c.bytes.data(), c.bytes.size());
        const GuestAddr result = kData + 0x2000;
        (void)memory.write_u32(result, c.flags);
        const std::string key = std::string("IsTextUnicode/") + c.line;
        EXPECT_EQ(primed("IsTextUnicode", {buf, static_cast<u32>(c.size), c.null_result ? 0 : result}),
                  oracle.ret(key)) << c.line;
        EXPECT_EQ(get_last_error(), oracle.err(key)) << c.line;
        if (!c.null_result) {
            EXPECT_EQ(memory.read_u32(result).value(), oracle.field(key, "out").value()) << c.line;
        }
    }
}

TEST_P(WineStaplesAdvapiTest, CryptSetProvParamMatchesWindows) {
    EXPECT_EQ(stdcall_bytes("CryptSetProvParam"), 16u);
    const GuestAddr out = kData + 0x100;
    const GuestAddr hprov_full = kData + 0x110, hprov_aes = kData + 0x118;
    ASSERT_EQ(call("CryptAcquireContextW", {hprov_full, 0, 0, 1 /*PROV_RSA_FULL*/, 0xF0000000u}), 1u);
    ASSERT_EQ(call("CryptAcquireContextW", {hprov_aes, 0, 0, 24 /*PROV_RSA_AES*/, 0xF0000000u}), 1u);
    const u64 full = read_ptr(hprov_full);
    const u64 aes = read_ptr(hprov_aes);
    const GuestAddr data = kData + 0x400;  // 256 zero bytes, as the probe passes
    (void)out;
    usize checked = 0;
    for (const auto& row : oracle.rows()) {
        if (row.section != "CryptSetProvParam" || (row.name != "full" && row.name != "aes")) continue;
        // "full data param=.. flags=.. ret=.. err=.." -- the second word is
        // "data", the fields follow.
        const u64 prov = row.name == "full" ? full : aes;
        const u32 param = static_cast<u32>(row.hex("param"));
        EXPECT_EQ(primed("CryptSetProvParam", {prov, param, data, 0}), row.hex("ret")) << param;
        EXPECT_EQ(get_last_error(), static_cast<u32>(row.hex("err"))) << row.name << " " << param;
        ++checked;
    }
    EXPECT_EQ(checked, 98u);
    const GuestAddr hwnd = kData + 0x600;
    write_ptr(hwnd, 0);
    // Absolute SECURITY_DESCRIPTOR: revision 1, DACL present, NULL DACL.
    const GuestAddr sd = kData + 0x700;
    (void)memory.write_u8(sd, 1);
    (void)memory.write_u16(sd + 2, 0x0004);
    struct Line {
        const char* name;
        u64 prov;
        u32 param;
        GuestAddr data;
        u32 flags;
    };
    const Line lines[] = {
        {"hwnd_null_prov", 0, 1, hwnd, 0},
        {"hwnd_null_prov_null_data", 0, 1, 0, 0},
        {"hwnd_null_prov_flags", 0, 1, hwnd, 1},
        {"hwnd_null_prov_other_param", 0, 2, hwnd, 0},
        {"hwnd_bogus_prov", 0x1234, 1, hwnd, 0},
        {"hwnd_ctx", full, 1, hwnd, 0},
        {"hwnd_ctx_null_data", full, 1, 0, 0},
        {"hwnd_ctx_flags", full, 1, hwnd, 0x80000000u},
        {"bogus_prov_param24", 0x1234, 24, 0, 0},
        {"bogus_prov_param99", 0x1234, 99, 0, 0},
        {"rng_null", full, 38, 0, 0},
        {"rng_flags", full, 38, 0, 1},
        {"rng_data", full, 38, hwnd, 0},
        {"deletekey_flags0", full, 24, 0, 0},
        {"deletekey_flags1", full, 24, 0, 1},
        {"pin_null", full, 32, 0, 0},
        {"pin", full, 32, data, 0},
        {"sig_pin", full, 33, data, 0},
        {"ui_prompt", full, 21, data, 0},
        {"ui_prompt_null", full, 21, 0, 0},
        {"pin_prompt", full, 44, data, 0},
        {"reader", full, 43, data, 0},
        {"secdesc_verify", full, 8, sd, 4},
        {"secdesc_verify_flags0", full, 8, sd, 0},
    };
    for (const Line& l : lines) {
        const std::string key = std::string("CryptSetProvParam/") + l.name;
        EXPECT_EQ(primed("CryptSetProvParam", {l.prov, l.param, l.data, l.flags}), oracle.ret(key)) << l.name;
        EXPECT_EQ(get_last_error(), oracle.err(key)) << l.name;
    }
    // A named key container: PP_DELETEKEY and the descriptor's flag checks
    // as measured (secdesc_named_*; the descriptor itself is not modelled).
    const GuestAddr hprov_named = kData + 0x120;
    const GuestAddr name = wstr(kData + 0x800, "vitreo_wsmp_test");
    ASSERT_EQ(call("CryptAcquireContextW", {hprov_named, name, 0, 1, 0x8 /*CRYPT_NEWKEYSET*/}), 1u);
    const u64 named = read_ptr(hprov_named);
    const Line named_lines[] = {
        {"secdesc_named_flags0", named, 8, sd, 0},
        {"secdesc_named_null", named, 8, 0, 4},
        {"secdesc_named_owner", named, 8, sd, 1},
        {"secdesc_named_bad_flags", named, 8, sd, 0x100},
        {"named_hwnd", named, 1, hwnd, 0},
        {"named_deletekey", named, 24, 0, 0},
        {"named_pin", named, 32, data, 0},
        {"named_rng", named, 38, 0, 0},
    };
    for (const Line& l : named_lines) {
        const std::string key = std::string("CryptSetProvParam/") + l.name;
        EXPECT_EQ(primed("CryptSetProvParam", {l.prov, l.param, l.data, l.flags}), oracle.ret(key)) << l.name;
        EXPECT_EQ(get_last_error(), oracle.err(key)) << l.name;
    }
    // Not modelled: the descriptor of a named container fails loudly.
    EXPECT_EQ(primed("CryptSetProvParam", {named, 8, sd, 4}), 0u);
    EXPECT_EQ(get_last_error(), 0x80090020u);  // NTE_FAIL
    (void)call("CryptReleaseContext", {named, 0});
    (void)call("CryptAcquireContextW", {hprov_named, name, 0, 1, 0x10 /*CRYPT_DELETEKEYSET*/});
    (void)call("CryptReleaseContext", {full, 0});
    // PP_CLIENT_HWND does not look at the context.
    EXPECT_EQ(primed("CryptSetProvParam", {full, 1, hwnd, 0}), oracle.ret("CryptSetProvParam/released_ctx"));
    EXPECT_EQ(get_last_error(), oracle.err("CryptSetProvParam/released_ctx"));
    (void)call("CryptReleaseContext", {aes, 0});
}

INSTANTIATE_TEST_SUITE_P(Bitness, WineStaplesAdvapiTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
