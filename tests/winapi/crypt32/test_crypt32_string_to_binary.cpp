// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_crypt32_string_to_binary.cpp
/// @brief CryptStringToBinaryA/W on every text and format of
///        tools/oracle_probe/crypt_string_to_binary_probe.c, against Windows'
///        output (tests/oracle_data/crypt_string_to_binary_probe.expected).
///
/// Not compared: the last error of a call that succeeds (Windows leaves that
/// of a decoding it tried before) and what a call that fails, or a decoding
/// CRYPT_STRING_HEX_ANY tried before the one it took, wrote to the buffer.

#include "crypt32_api_harness.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <sstream>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::test;

namespace {

using Row = std::vector<std::string>;

std::vector<Row> expected_rows() {
    std::ifstream in(std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "oracle_data" /
                     "crypt_string_to_binary_probe.expected");
    EXPECT_TRUE(in.good());
    std::vector<Row> rows;
    for (std::string line; std::getline(in, line);) {
        Row row;
        std::istringstream columns(line + "\t|");
        for (std::string column; std::getline(columns, column, '\t');) row.push_back(column);
        row.pop_back();
        rows.push_back(std::move(row));
    }
    return rows;
}

u32 number(const std::string& text) { return static_cast<u32>(std::stoul(text, nullptr, 16)); }
std::string bytes_of(const std::string& digits) {
    std::string out;
    for (usize i = 0; i + 1 < digits.size(); i += 2) out.push_back(static_cast<char>(number(digits.substr(i, 2))));
    return out;
}

class StringToBinary : public testing::TestWithParam<bool> {
protected:
    CryptApi api{GetParam()};
    static constexpr usize kRoom = 160;
    const GuestAddr source = api.alloc(2048), out = api.alloc(kRoom), size = api.alloc(4), skip = api.alloc(4),
                    format = api.alloc(4);

    /// The text at `source` with zeros behind it, as the probe has it.
    void put(const std::string& raw) {
        std::vector<u8> bytes(2048);
        std::copy(raw.begin(), raw.end(), bytes.begin());
        ASSERT_TRUE(api.memory().write_bytes(source, bytes.data(), bytes.size()).is_ok());
    }
    static std::string widened(const std::string& text) {
        std::string raw;
        for (const char c : text) raw += {c, '\0'};
        return raw;
    }

    /// Calls and compares with ok, error, size, skip, format, bytes at
    /// row[at...]. `known` is how much of the buffer the text decides.
    void check(bool wide, u32 length, u32 flags, u32 room, bool null, const Row& row, usize at, usize known = kRoom) {
        const std::vector<u8> fill(kRoom, 0xcc);
        ASSERT_TRUE(api.memory().write_bytes(out, fill.data(), fill.size()).is_ok());
        api.write_u32(size, room);
        api.write_u32(skip, 0x77);
        api.write_u32(format, 0x88);
        set_last_error(0xdead);
        const u64 ok = api.call(wide ? "CryptStringToBinaryW" : "CryptStringToBinaryA",
                                {source, length, flags, null ? 0 : out, size, skip, format});
        const std::string what = row[0] + (wide ? " W " : " A ") + bytes_of(row[1]) + " flags " + hex(flags);
        ASSERT_EQ(hex(ok), row[at]) << what;
        if (ok == 0) EXPECT_EQ(hex(get_last_error()), row[at + 1]) << what;
        EXPECT_EQ(hex(api.u32_at(size)), row[at + 2]) << what;
        EXPECT_EQ(hex(api.u32_at(skip)), row[at + 3]) << what;
        EXPECT_EQ(hex(api.u32_at(format)), row[at + 4]) << what;
        if (ok == 0) return;
        if ((flags & 0xff) == 8) known = std::min<usize>(known, number(row[at + 2]));
        std::string windows = row[at + 5];
        usize zeros = 0;
        if (const usize plus = windows.find('+'); plus != std::string::npos) {
            zeros = number(windows.substr(plus + 1));
            windows.resize(plus);
        }
        std::string wanted = bytes_of(windows) + std::string(zeros, '\0');
        wanted.resize(kRoom, '\xcc');
        std::string actual(kRoom, '\0');
        ASSERT_TRUE(api.memory().read_bytes(out, reinterpret_cast<u8*>(actual.data()), kRoom).is_ok());
        EXPECT_EQ(actual.substr(0, known), wanted.substr(0, known)) << what;
    }
};

TEST_P(StringToBinary, EveryTextAndFormat) {
    std::map<std::pair<std::string, u32>, Row> narrow, wide;
    for (const Row& row : expected_rows()) {
        if (row[0] != "bin" && row[0] != "wide") continue;
        std::istringstream flags(row[2]);
        for (std::string flag; std::getline(flags, flag, ',');) {
            (row[0] == "bin" ? narrow : wide)[{row[1], number(flag)}] = row;
        }
    }
    ASSERT_GT(narrow.size(), 14000u);
    for (const auto& [key, row] : narrow) {
        const std::string text = bytes_of(key.first);
        const u32 length = static_cast<u32>(text.size());
        put(text);
        check(false, length, key.second, kRoom, false, row, 3);
        put(widened(text));
        // Where CRYPT_STRING_ANY ends as the binary format, the bytes behind
        // the converted text are whatever Windows had there.
        const auto differs = wide.find(key);
        const bool any_binary = key.second == 0x20000007 && differs != wide.end();
        check(true, length, key.second, kRoom, false, differs == wide.end() ? row : differs->second, 3,
              any_binary ? text.size() : kRoom);
        if (HasFailure()) return;
    }
}

TEST_P(StringToBinary, BuffersAndLengths) {
    usize calls = 0;
    for (const Row& row : expected_rows()) {
        if (row[0] != "callA" && row[0] != "callW") continue;
        const bool wide = row[0] == "callW";
        const std::string text = bytes_of(row[1]);
        put(wide ? widened(text) : text);
        const bool any_binary = wide && row[3] == "20000007";
        check(wide, number(row[2]), number(row[3]), number(row[4]), row[5] == "1", row, 6, any_binary ? text.size() : kRoom);
        ++calls;
    }
    EXPECT_EQ(calls, 106u);
}

TEST_P(StringToBinary, CharactersOutsideTheCodePage) {
    usize calls = 0;
    for (const Row& row : expected_rows()) {
        if (row[0] != "oddW") continue;
        put(bytes_of(row[1]));
        const u32 flags = number(row[2]);
        // The binary format copies on behind the text, to whatever follows it.
        check(true, 0, flags, kRoom, false, row, 3, (flags & 0xff) == 2 ? row[1].size() / 2 : kRoom);
        ++calls;
    }
    EXPECT_EQ(calls, 54u);
}

TEST_P(StringToBinary, MissingArguments) {
    put("YWJj");
    api.write_u32(size, 8);
    EXPECT_EQ(api.call("CryptStringToBinaryA", {source, 0, 1, out, size, 0, 0}), 1u);
    EXPECT_EQ(api.u32_at(size), 3u);
    for (const char* name : {"CryptStringToBinaryA", "CryptStringToBinaryW"}) {
        api.write_u32(size, 8);
        set_last_error(0xdead);
        EXPECT_EQ(api.call(name, {0, 0, 1, out, size, 0, 0}), 0u);
        EXPECT_EQ(get_last_error(), 0x57u);
        EXPECT_EQ(api.u32_at(size), 8u);
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, StringToBinary, testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace
