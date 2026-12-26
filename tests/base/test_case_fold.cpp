/// @file test_case_fold.cpp
/// @brief The ASCII case fold in vitreo/case_fold.hpp.
///
/// ASCII maps exactly 0x41-0x5A to 0x61-0x7A and nothing else. The host-libc
/// tests pin why replacing a `std::tolower`/`towlower` copy with ascii_* is
/// neutral: the host never calls setlocale, and in the "C" locale only the
/// ASCII letters have case mappings (C11 7.4.2, 7.30.3).

#include <gtest/gtest.h>
#include <vitreo/case_fold.hpp>

#include <cctype>
#include <clocale>
#include <cwctype>
#include <string>

using namespace vitreo;

TEST(CaseFold, AsciiLowerMapsOnlyAtoZ) {
    for (int b = 0; b < 256; ++b) {
        const char c = static_cast<char>(b);
        const char expected = (b >= 0x41 && b <= 0x5A) ? static_cast<char>(b + 0x20) : c;
        EXPECT_EQ(ascii_lower(c), expected) << b;
    }
    EXPECT_EQ(ascii_lower(u'\u00C9'), u'\u00C9');
    EXPECT_EQ(ascii_lower(U'\U00010400'), U'\U00010400');
    EXPECT_EQ(ascii_lower(0x5Au), 0x7Au);
}

TEST(CaseFold, AsciiUpperMapsOnlyLowercaseAtoZ) {
    for (int b = 0; b < 256; ++b) {
        const char c = static_cast<char>(b);
        const char expected = (b >= 0x61 && b <= 0x7A) ? static_cast<char>(b - 0x20) : c;
        EXPECT_EQ(ascii_upper(c), expected) << b;
    }
    EXPECT_EQ(ascii_upper(u'\u00E9'), u'\u00E9');
}

TEST(CaseFold, StringFoldsKeepLengthAndNonAscii) {
    EXPECT_EQ(ascii_to_lower(std::string_view("Content-TYPE \xC9")), "content-type \xC9");
    EXPECT_EQ(ascii_to_upper(std::string_view("msiexec.exe")), "MSIEXEC.EXE");
    EXPECT_EQ(ascii_to_lower(std::u16string_view(u"C:\\Windows\\\u00C9")), u"c:\\windows\\\u00C9");
    EXPECT_EQ(ascii_to_upper(std::wstring_view(L"aero\u00E9")), L"AERO\u00E9");
}

TEST(CaseFold, IequalsComparesLengthThenFoldedUnits) {
    EXPECT_TRUE(ascii_iequals(std::string_view("Default"), std::string_view("dEFAULT")));
    EXPECT_FALSE(ascii_iequals(std::string_view("ab"), std::string_view("abc")));
    EXPECT_FALSE(ascii_iequals(std::string_view("\xC9"), std::string_view("\xE9")));
    EXPECT_FALSE(ascii_iequals(std::u16string_view(u"\u00C9"), std::u16string_view(u"\u00E9")));
    EXPECT_TRUE(ascii_iequals(std::wstring_view(L"WinSta0"), std::wstring_view(L"winsta0")));
    EXPECT_TRUE(ascii_iequals(std::u16string_view(u"\u00E9X"), std::string_view("\xE9x")));
}

TEST(CaseFold, HostCLocaleNarrowFoldIsAscii) {
    ASSERT_STREQ(std::setlocale(LC_CTYPE, nullptr), "C");
    for (int b = 0; b < 256; ++b) {
        EXPECT_EQ(std::tolower(b), static_cast<int>(ascii_lower(static_cast<unsigned char>(b)))) << b;
        EXPECT_EQ(std::toupper(b), static_cast<int>(ascii_upper(static_cast<unsigned char>(b)))) << b;
    }
}

TEST(CaseFold, HostCLocaleWideFoldIsAscii) {
    ASSERT_STREQ(std::setlocale(LC_CTYPE, nullptr), "C");
    for (std::wint_t u = 0; u < 0x10000; ++u) {
        EXPECT_EQ(std::towlower(u), ascii_lower(u)) << u;
        EXPECT_EQ(std::towupper(u), ascii_upper(u)) << u;
    }
}
