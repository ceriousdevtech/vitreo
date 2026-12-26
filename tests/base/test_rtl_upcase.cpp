/// @file test_rtl_upcase.cpp
/// @brief vitreo::rtl_upcase against RtlUpcaseUnicodeChar as Windows reports it.
///
/// Expected values are the "up first last delta" rows of
/// tests/oracle_data/rtl_strings_probe.expected (delta is a 16-bit two's
/// complement offset). A unit outside every row maps to itself; that probe
/// also records "upcase_vs_ntdll_towupper diffs=0", so this is the table
/// CompareStringOrdinal(bIgnoreCase=TRUE) and file-name matching use.

#include <gtest/gtest.h>
#include <vitreo/case_fold.hpp>

#include <string>

using namespace vitreo;

TEST(RtlUpcase, MappedRunsFromTheProbe) {
    EXPECT_EQ(rtl_upcase(u'a'), u'A');            // up 0061 007a ffe0
    EXPECT_EQ(rtl_upcase(u'z'), u'Z');
    EXPECT_EQ(rtl_upcase(u'\u00E0'), u'\u00C0');  // up 00e0 00f6 ffe0
    EXPECT_EQ(rtl_upcase(u'\u00FE'), u'\u00DE');  // up 00f8 00fe ffe0
    EXPECT_EQ(rtl_upcase(u'\u00FF'), u'\u0178');  // up 00ff 00ff 0079
    EXPECT_EQ(rtl_upcase(u'\u01C6'), u'\u01C4');  // up 01c6 01c6 fffe
    EXPECT_EQ(rtl_upcase(u'\u03B1'), u'\u0391');  // up 03b1 03c1 ffe0
    EXPECT_EQ(rtl_upcase(u'\u03C3'), u'\u03A3');  // up 03c3 03cb ffe0
    EXPECT_EQ(rtl_upcase(u'\u0450'), u'\u0400');  // up 0450 045f ffb0
    EXPECT_EQ(rtl_upcase(u'\u24D0'), u'\u24B6');  // up 24d0 24e9 ffe6
    EXPECT_EQ(rtl_upcase(u'\u2C65'), u'\u023A');  // up 2c65 2c65 d5d5
    EXPECT_EQ(rtl_upcase(u'\uFF41'), u'\uFF21');  // up ff41 ff5a ffe0
}

TEST(RtlUpcase, UnitsOutsideEveryRunAreUnchanged) {
    for (char16_t c : {u'A', u'@', u'[', u'\u00B5', u'\u00DF', u'\u00F7', u'\u0131', u'\u017F',
                       u'\u01C5', u'\u03C2', char16_t{0xD801}, char16_t{0xDC28}, u'\uFFFF'}) {
        EXPECT_EQ(rtl_upcase(c), c) << static_cast<unsigned>(c);
    }
}

TEST(RtlUpcase, StringIsUnitByUnit) {
    EXPECT_EQ(rtl_upcase(std::u16string_view(u"caf\u00E9.txt")), u"CAF\u00C9.TXT");
    EXPECT_EQ(rtl_upcase(std::u16string_view(u"\u00B5x\u03C2")), u"\u00B5X\u03C2");
    EXPECT_EQ(rtl_upcase(std::u16string_view(u"\U00010428")), u"\U00010428");
}
