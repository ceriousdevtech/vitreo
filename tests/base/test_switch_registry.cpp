// SPDX-License-Identifier: LGPL-2.1-only
//
// Contract tests for the switch registry (vitreo/switch.hpp).
//
// Every expected value below comes from the documented rule of its Parse
// kind, which in turn is the interpretation of the raw getenv site named
// beside the rule in src/core/base/switch_registry.cpp. The rules decide
// what a user's VITREO_* setting means, so a change here is a behaviour
// change for every switch declared with that rule.

#include <vitreo/switch.hpp>

#include "../support/switches_testing.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

// The test's own table: defined and registered exactly as a product area
// does it (see src/winapi/com/com_switches.cpp).
namespace vitreo::switches::test_table {

#define VITREO_SWITCH VITREO_SWITCH_DEFINE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DEFINE_VIEW
#include "test_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

namespace {

constinit const Switch* const k_entries[] = {
#define VITREO_SWITCH VITREO_SWITCH_ADDRESS
#define VITREO_SWITCH_VIEW VITREO_SWITCH_ADDRESS
#include "test_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW
};

constexpr const char* kAreaName = "tests/base/switch_registry";
constinit Area g_area{kAreaName, k_entries, sizeof(k_entries) / sizeof(k_entries[0])};
const AreaRegistrar g_registrar{g_area};

}  // namespace

}  // namespace vitreo::switches::test_table

namespace {

using namespace vitreo;
using namespace vitreo::switches::test_table;
using switches::FlagSwitch;
using switches::IntegerSwitch;
using switches::test_seam::ScopedMarkerPath;
using switches::test_seam::ScopedSwitchOverride;

// The edge values every rule is checked against; nullptr is "unset".
constexpr const char* kValues[] = {nullptr, "", "0", "1", "00", "off", "x"};
constexpr usize kValueCount = sizeof(kValues) / sizeof(kValues[0]);

[[nodiscard]] std::string shown(const char* value) {
    return value == nullptr ? "<unset>" : "\"" + std::string(value) + "\"";
}

struct FlagCase {
    const FlagSwitch* entry;
    //            unset  ""     "0"    "1"    "00"   "off"  "x"
    bool expected[kValueCount];
};

void expect_flag(const FlagCase& c) {
    ScopedSwitchOverride scope(*c.entry, nullptr);
    for (usize i = 0; i < kValueCount; ++i) {
        scope.set(kValues[i]);
        EXPECT_EQ(c.entry->read_now(), c.expected[i])
            << c.entry->info().id << " read_now with " << shown(kValues[i]);
        EXPECT_EQ(c.entry->enabled(), c.expected[i])
            << c.entry->info().id << " enabled with " << shown(kValues[i]);
    }
}

TEST(SwitchRegistryTest, FlagRulesWithDefaultOff) {
    const FlagCase cases[] = {
        //                         unset  ""     "0"    "1"    "00"   "off"  "x"
        {&t_present,              {false, true,  true,  true,  true,  true,  true}},
        {&t_non_empty,            {false, false, true,  true,  true,  true,  true}},
        {&t_first1,               {false, false, false, true,  false, false, false}},
        {&t_not_first0,           {false, true,  false, true,  false, true,  true}},
        {&t_non_empty_not_first0, {false, false, false, true,  false, true,  true}},
        {&t_not0_exact,           {false, true,  false, true,  true,  true,  true}},
        {&t_not_str0_non_empty,   {false, false, false, true,  true,  true,  true}},
        {&t_not0_or_off,          {false, true,  false, true,  true,  false, true}},
        {&t_yes_char,             {false, false, false, true,  false, false, false}},
        {&t_pctrace,              {false, false, false, true,  true,  true,  true}},
        {&t_exactly1,             {false, false, false, true,  false, false, false}},
    };
    for (const FlagCase& c : cases) expect_flag(c);
}

TEST(SwitchRegistryTest, FlagRulesWithDefaultOn) {
    // Only the unset column differs from the Default Off table: the Default
    // is what an absent variable means, and a present one never consults it.
    const FlagCase cases[] = {
        //                    unset ""     "0"    "1"    "00"   "off"  "x"
        {&t_non_empty_on,    {true, false, true,  true,  true,  true,  true}},
        {&t_not_first0_on,   {true, true,  false, true,  false, true,  true}},
        {&t_not0_exact_on,   {true, true,  false, true,  true,  true,  true}},
        {&t_not0_or_off_on,  {true, true,  false, true,  true,  false, true}},
        {&t_yes_char_on,     {true, false, false, true,  false, false, false}},
        {&t_exactly1_on,     {true, false, false, true,  false, false, false}},
    };
    for (const FlagCase& c : cases) expect_flag(c);
}

TEST(SwitchRegistryTest, FlagRuleWordValues) {
    ScopedSwitchOverride yes(t_yes_char, "y");
    EXPECT_TRUE(t_yes_char.enabled());
    yes.set("Yes");
    EXPECT_TRUE(t_yes_char.enabled());
    yes.set("true");
    EXPECT_FALSE(t_yes_char.enabled());

    ScopedSwitchOverride pctrace(t_pctrace, "false");
    EXPECT_FALSE(t_pctrace.enabled());
    pctrace.set("no");
    EXPECT_FALSE(t_pctrace.enabled());
    pctrace.set("No");  // the comparison is exact
    EXPECT_TRUE(t_pctrace.enabled());

    // Not0Exact and Not0OrOff look at the whole text, NotFirst0 only at the
    // first character.
    ScopedSwitchOverride exact(t_not0_exact, "0x");
    EXPECT_TRUE(t_not0_exact.enabled());
    ScopedSwitchOverride first(t_not_first0, "0x");
    EXPECT_FALSE(t_not_first0.enabled());
    ScopedSwitchOverride off(t_not0_or_off, "OFF");
    EXPECT_TRUE(t_not0_or_off.enabled());
}

TEST(SwitchRegistryTest, Exactly1IsTheWholeTextOne) {
    // d3d11_deferred.cpp, device_lock_profile.{hpp,cpp}, graphics_locks.cpp:
    //   value != nullptr && std::strcmp(value, "1") == 0
    // First1 would also take "10" and "1x"; this rule does not.
    ScopedSwitchOverride scope(t_exactly1, nullptr);
    for (const char* value :
         {static_cast<const char*>(nullptr), "", "0", "1", "10", "1x", "01", " 1",
          "1 ", "+1", "true", "on", "y"}) {
        scope.set(value);
        const bool original = value != nullptr && std::strcmp(value, "1") == 0;
        EXPECT_EQ(t_exactly1.enabled(), original) << shown(value);
        EXPECT_EQ(t_exactly1.read_now(), original) << shown(value);
    }
}

struct IntegerCase {
    const char* value;
    u64 expected;
    bool is_set;
};

void expect_integer(const IntegerSwitch& entry, const std::vector<IntegerCase>& cases) {
    ScopedSwitchOverride scope(entry, nullptr);
    for (const IntegerCase& c : cases) {
        scope.set(c.value);
        const switches::IntegerReading now = entry.read_now();
        EXPECT_EQ(now.value, c.expected)
            << entry.info().id << " read_now with " << shown(c.value);
        EXPECT_EQ(now.is_set, c.is_set)
            << entry.info().id << " read_now with " << shown(c.value);
        scope.reset();
        EXPECT_EQ(entry.value(), c.expected)
            << entry.info().id << " value with " << shown(c.value);
        EXPECT_EQ(entry.is_set(), c.is_set)
            << entry.info().id << " is_set with " << shown(c.value);
    }
}

TEST(SwitchRegistryTest, AtoiTakesWhateverAtoiReturns) {
    expect_integer(t_atoi, {
        {nullptr, 7, false},
        {"", 0, true},
        {"0", 0, true},
        {"1", 1, true},
        {"00", 0, true},
        {"off", 0, true},
        {"x", 0, true},
        {"12x", 12, true},
    });
    ScopedSwitchOverride negative(t_atoi, "-3");
    EXPECT_EQ(t_atoi.value_int(), -3);
    EXPECT_EQ(t_atoi.value(), static_cast<u64>(-3LL));
}

TEST(SwitchRegistryTest, U32RangeRejectsAnythingButAWholeDecimalInRange) {
    ::testing::internal::CaptureStderr();
    expect_integer(t_u32_range, {
        {nullptr, 8, false},
        {"", 8, false},
        {"1", 1, true},
        {"64", 64, true},
        {"07", 7, true},
    });
    // In range and well formed: nothing is printed.
    EXPECT_EQ(::testing::internal::GetCapturedStderr(), "");

    ::testing::internal::CaptureStderr();
    expect_integer(t_u32_range, {
        {"0", 8, false},
        {"00", 8, false},
        {"65", 8, false},
        {"off", 8, false},
        {"x", 8, false},
        {"12x", 8, false},
    });
    EXPECT_NE(::testing::internal::GetCapturedStderr().find("IGNORED"),
              std::string::npos);
}

TEST(SwitchRegistryTest, U32RangeInheritsStrtoulsLeniency) {
    // env_u32 called strtoul(v, &end, 10) and required end to be the
    // terminator and the result to be in lo..hi (here 1..64). strtoul itself
    // skips leading white space, takes a sign, and negates in unsigned long.
    ::testing::internal::CaptureStderr();
    expect_integer(t_u32_range, {
        {" 1", 1, true},    // leading white space is skipped
        {"+7", 7, true},    // an explicit plus sign
        {"-1", 8, false},   // ULONG_MAX: out of range
        {"0x10", 8, false}, // stops at 'x': not the whole string
        {"1 ", 8, false},   // trailing space: not the whole string
        {"99999999999999999999999", 8, false},  // saturates at ULONG_MAX
        {"-18446744073709551615", 1, true},     // -(ULONG_MAX) wraps to 1
    });
    (void)::testing::internal::GetCapturedStderr();
}

TEST(SwitchRegistryTest, U32RangeSaysWhatItIgnored) {
    ScopedSwitchOverride scope(t_u32_range, "65");
    ::testing::internal::CaptureStderr();
    EXPECT_EQ(t_u32_range.value_u32(), 8u);
    EXPECT_EQ(::testing::internal::GetCapturedStderr(),
              "[switch-test] VITREO_TEST_SW_U32=65 IGNORED: expected 1..64\n");
    // Latched: asking again neither re-reads nor prints again.
    ::testing::internal::CaptureStderr();
    EXPECT_EQ(t_u32_range.value_u32(), 8u);
    EXPECT_EQ(::testing::internal::GetCapturedStderr(), "");
}

// The value texts the silent and signed parses are checked against.
constexpr const char* kNumberTexts[] = {
    nullptr, "", "0", "1", "2", "7", "8", "20", "50", "80", "65536", "65537",
    "4294967295", "4294967296", "18446744073709551615",
    "99999999999999999999999", "-99999999999999999999999", " 7", "+7", "-1",
    "-5", "7 ", "12x", "0x10", "x", "off", " ", "-",
};

// runtime/diagnostics/hostcall_ring.cpp, VITREO_HOSTCALL_DUMP_LIMIT, as it
// stood before the registry.
[[nodiscard]] size_t original_dump_limit(const char* value) {
    if (!value) return size_t{80};
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(value, &end, 10);
    if (end == value || *end != '\0' || parsed == 0) return size_t{80};
    return static_cast<size_t>(std::min(parsed, 65536ul));
}

// The same file's VITREO_HOSTCALL_OUT_ARG (HOSTCALL_ARG_COUNT is 8).
[[nodiscard]] size_t original_out_arg(const char* value) {
    constexpr size_t kArgCount = 8;
    if (!value) return 0;
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(value, &end, 10);
    return end != value && *end == '\0' && parsed < kArgCount
               ? static_cast<size_t>(parsed)
               : 0;
}

TEST(SwitchRegistryTest, SilentRangeMatchesTheHostcallRingParses) {
    ::testing::internal::CaptureStderr();
    {
        ScopedSwitchOverride nonzero(t_silent_nonzero, nullptr);
        ScopedSwitchOverride bounded(t_silent_bounded, nullptr);
        for (const char* value : kNumberTexts) {
            nonzero.set(value);
            // The site keeps its cap: min(value, 65536).
            EXPECT_EQ(static_cast<size_t>(
                          std::min<u64>(t_silent_nonzero.value(), 65536)),
                      original_dump_limit(value))
                << shown(value);
            EXPECT_EQ(static_cast<size_t>(std::min<u64>(
                          t_silent_nonzero.read_now().value, 65536)),
                      original_dump_limit(value))
                << shown(value);
            bounded.set(value);
            EXPECT_EQ(static_cast<size_t>(t_silent_bounded.value()),
                      original_out_arg(value))
                << shown(value);
            EXPECT_EQ(static_cast<size_t>(t_silent_bounded.read_now().value),
                      original_out_arg(value))
                << shown(value);
        }
        // A value above 32 bits is kept whole, not truncated.
        nonzero.set("4294967297");
        EXPECT_EQ(t_silent_nonzero.value(), 4294967297ull);
        EXPECT_TRUE(t_silent_nonzero.is_set());
    }
    // Neither site ever printed anything, whatever the text.
    EXPECT_EQ(::testing::internal::GetCapturedStderr(), "");
}

TEST(SwitchRegistryTest, U32RangeWithoutATagIsSilent) {
    ::testing::internal::CaptureStderr();
    expect_integer(t_u32_untagged, {
        {nullptr, 8, false},
        {"", 8, false},
        {"1", 1, true},
        {"64", 64, true},
        {"0", 8, false},
        {"65", 8, false},
        {"x", 8, false},
        {"12x", 8, false},
    });
    EXPECT_EQ(::testing::internal::GetCapturedStderr(), "");
}

// graphics/metal/metal_submit_queue.mm (and the three other VITREO_LONG_WAITS
// sites): the threshold in nanoseconds, -1 when the variable is absent.
[[nodiscard]] long long original_long_waits(const char* e) {
    if (e == nullptr) return -1LL;
    const long ms = std::strtol(e, nullptr, 10);
    return static_cast<long long>(ms > 1 ? ms : 20) * 1000000LL;
}

TEST(SwitchRegistryTest, StrtolIsStrtolOfAPresentValue) {
    ScopedSwitchOverride scope(t_strtol, nullptr);
    for (const char* value : kNumberTexts) {
        scope.set(value);
        const long expected =
            value != nullptr ? std::strtol(value, nullptr, 10) : 0;
        EXPECT_EQ(t_strtol.value_i64(), static_cast<i64>(expected))
            << shown(value);
        EXPECT_EQ(static_cast<i64>(t_strtol.read_now().value),
                  static_cast<i64>(expected))
            << shown(value);
        // Present is set under this rule, the empty string included.
        EXPECT_EQ(t_strtol.is_set(), value != nullptr) << shown(value);
        EXPECT_EQ(t_strtol.is_present(), value != nullptr) << shown(value);
    }
    // The site's own arithmetic on top of the row, for the values it does
    // not overflow on.
    for (const char* value :
         {static_cast<const char*>(nullptr), "", "0", "1", "2", "20", "50",
          "-5", "12x", " 7", "x"}) {
        scope.set(value);
        const long ms = static_cast<long>(t_strtol.value_i64());
        const long long threshold =
            !t_strtol.is_set()
                ? -1LL
                : static_cast<long long>(ms > 1 ? ms : 20) * 1000000LL;
        EXPECT_EQ(threshold, original_long_waits(value)) << shown(value);
    }
}

TEST(SwitchRegistryTest, IsPresentIsPlainPresenceUnderEveryIntegerRule) {
    struct Case {
        const IntegerSwitch* entry;
        const char* value;
        bool present;
        bool is_set;
    };
    const Case cases[] = {
        // Rules that take any present text: set whenever present.
        {&t_atoi, nullptr, false, false},
        {&t_atoi, "", true, true},
        {&t_atoi, "x", true, true},
        {&t_u64_base10, nullptr, false, false},
        {&t_u64_base10, "", true, true},
        {&t_strtol, "", true, true},
        // Rules that can reject a present value: present, yet not set.
        {&t_u32_range, nullptr, false, false},
        {&t_u32_range, "", true, false},
        {&t_u32_range, "7", true, true},
        {&t_u64_digits, nullptr, false, false},
        {&t_u64_digits, "", true, false},
        {&t_u64_digits, "off", true, false},
        {&t_u64_digits, "3", true, true},
        {&t_silent_nonzero, nullptr, false, false},
        {&t_silent_nonzero, "", true, false},
        {&t_silent_nonzero, "0", true, false},
        {&t_silent_nonzero, "9", true, true},
    };
    ::testing::internal::CaptureStderr();
    for (const Case& c : cases) {
        ScopedSwitchOverride scope(*c.entry, c.value);
        const bool original = std::getenv(c.entry->info().name) != nullptr;
        ASSERT_EQ(original, c.present);
        EXPECT_EQ(c.entry->is_present(), original)
            << c.entry->info().id << " " << shown(c.value);
        EXPECT_EQ(c.entry->is_set(), c.is_set)
            << c.entry->info().id << " " << shown(c.value);
        const switches::IntegerReading now = c.entry->read_now();
        EXPECT_EQ(now.present, original)
            << c.entry->info().id << " read_now " << shown(c.value);
        EXPECT_EQ(now.is_set, c.is_set)
            << c.entry->info().id << " read_now " << shown(c.value);
    }
    (void)::testing::internal::GetCapturedStderr();

    // Latched with the value: a later change of the environment is not seen.
    ScopedSwitchOverride scope(t_u64_digits, "");
    EXPECT_TRUE(t_u64_digits.is_present());
    ::unsetenv("VITREO_TEST_SW_U64_DIGITS");
    EXPECT_TRUE(t_u64_digits.is_present());
    EXPECT_FALSE(t_u64_digits.read_now().present);
}

TEST(SwitchRegistryTest, StringIsSetIsPlainPresence) {
    // String rows have no second accessor: is_set() is getenv != nullptr,
    // and c_str() is nullptr for unset and "" for set-but-empty (with a
    // nullptr Default).
    ScopedSwitchOverride scope(t_string, nullptr);
    for (const char* value :
         {static_cast<const char*>(nullptr), "", "0", "text"}) {
        scope.set(value);
        EXPECT_EQ(t_string.is_set(), value != nullptr) << shown(value);
        if (value == nullptr) {
            EXPECT_EQ(t_string.c_str(), nullptr);
            EXPECT_EQ(t_string.read_now(), nullptr);
        } else {
            ASSERT_NE(t_string.c_str(), nullptr) << shown(value);
            EXPECT_STREQ(t_string.c_str(), value);
            EXPECT_STREQ(t_string.read_now(), value);
        }
    }
}

TEST(SwitchRegistryTest, U64StrtoullIsStrtoullOfAPresentValue) {
    expect_integer(t_u64_base10, {
        {nullptr, 5, false},
        {"", 0, true},
        {"0", 0, true},
        {"1", 1, true},
        {"00", 0, true},
        {"off", 0, true},
        {"x", 0, true},
        {"12x", 12, true},
        {"0x10", 0, true},
        {"18446744073709551615", std::numeric_limits<u64>::max(), true},
    });
    expect_integer(t_u64_base0, {
        {nullptr, 5, false},
        {"", 0, true},
        {"0x10", 16, true},
        {"010", 8, true},
        {"10", 10, true},
    });
    ScopedSwitchOverride truncated(t_u64_base0, "0x146edb500");
    EXPECT_EQ(t_u64_base0.value_u32(), 0x46edb500u);
}

TEST(SwitchRegistryTest, U64DigitsFallsBackWithoutADigit) {
    expect_integer(t_u64_digits, {
        {nullptr, 5, false},
        {"", 5, false},
        {"0", 0, true},
        {"1", 1, true},
        {"00", 0, true},
        {"off", 5, false},
        {"x", 5, false},
        {"12x", 12, true},
    });
}

TEST(SwitchRegistryTest, U64DigitsInheritsStrtoullsLeniency) {
    // env_u64_or: empty gives the fallback; otherwise strtoull(s, &end, 10),
    // and the fallback only when nothing was converted (end == s).
    const u64 max = std::numeric_limits<u64>::max();
    expect_integer(t_u64_digits, {
        {" 1", 1, true},     // leading white space is skipped
        {"+7", 7, true},
        {"-1", max, true},   // negated in unsigned long long
        {"0x10", 0, true},   // converts the "0", stops at 'x'
        {"99999999999999999999999", max, true},  // saturates
        {" ", 5, false},     // white space only: nothing converted
        {"-", 5, false},     // a sign with no digit: nothing converted
    });
}

TEST(SwitchRegistryTest, StringKeepsTheTextAndItsOwnCopy) {
    ScopedSwitchOverride scope(t_string, nullptr);
    EXPECT_EQ(t_string.c_str(), nullptr);
    EXPECT_FALSE(t_string.is_set());

    for (const char* value : {"", "0", "1", "00", "off", "x"}) {
        scope.set(value);
        ASSERT_NE(t_string.c_str(), nullptr) << shown(value);
        EXPECT_STREQ(t_string.c_str(), value);
        EXPECT_TRUE(t_string.is_set()) << shown(value);
    }

    scope.set("first");
    const char* first = t_string.c_str();
    ASSERT_NE(first, nullptr);
    EXPECT_NE(first, static_cast<const char*>(
                         std::getenv("VITREO_TEST_SW_STRING")));  // a copy
    EXPECT_EQ(t_string.c_str(), first);                      // latched
    // Text already handed out survives both a later change of the variable
    // and a dropped latch.
    scope.set("second");
    EXPECT_STREQ(first, "first");
    EXPECT_STREQ(t_string.c_str(), "second");
    EXPECT_STREQ(t_string.read_now(), "second");
}

TEST(SwitchRegistryTest, StringDefaultAppliesOnlyWhenAbsent) {
    ScopedSwitchOverride scope(t_string_default, nullptr);
    EXPECT_STREQ(t_string_default.c_str(), "fallback");
    EXPECT_FALSE(t_string_default.is_set());
    scope.set("");
    EXPECT_STREQ(t_string_default.c_str(), "");
    EXPECT_TRUE(t_string_default.is_set());
}

// freeze_emitter_environment: an every-call User flag that can change what
// the JIT emits (and has no marker) keeps its first reading after the freeze
// -- the translation store key froze that variable at static init anyway --
// while a NoEmitter every-call flag still asks the environment each time.
// Before the freeze both re-read every call.
TEST(SwitchRegistryTest, FreezeHoldsEveryCallEmitterFlagsOnly) {
    ::setenv("VITREO_TEST_SW_EMIT_EVERY", "1", 1);
    ::setenv("VITREO_TEST_SW_PLAIN_EVERY", "1", 1);
    EXPECT_TRUE(t_emit_every.read_now());
    ::unsetenv("VITREO_TEST_SW_EMIT_EVERY");
    EXPECT_FALSE(t_emit_every.read_now()) << "unfrozen: every call reads";

    ::setenv("VITREO_TEST_SW_EMIT_EVERY", "1", 1);
    switches::freeze_emitter_environment();
    EXPECT_TRUE(switches::emitter_environment_frozen());
    EXPECT_TRUE(t_emit_every.read_now());
    EXPECT_TRUE(t_plain_every.read_now());
    ::unsetenv("VITREO_TEST_SW_EMIT_EVERY");
    ::unsetenv("VITREO_TEST_SW_PLAIN_EVERY");
    EXPECT_TRUE(t_emit_every.read_now()) << "frozen: the first reading holds";
    EXPECT_FALSE(t_plain_every.read_now()) << "NoEmitter flags are never frozen";

    switches::thaw_emitter_environment_for_test();
    EXPECT_FALSE(t_emit_every.read_now());
}

TEST(SwitchRegistryTest, OneLatchServesEveryReader) {
    ScopedSwitchOverride scope(t_latch, "1");
    EXPECT_FALSE(t_latch.resolved());
    EXPECT_TRUE(t_latch.enabled());
    EXPECT_TRUE(t_latch.resolved());

    // A later change of the environment does not reach a latched switch...
    ::unsetenv("VITREO_TEST_SW_LATCH");
    EXPECT_TRUE(t_latch.enabled());
    // ...but read_now sees it, and leaves the latch alone.
    EXPECT_FALSE(t_latch.read_now());
    EXPECT_TRUE(t_latch.enabled());

    // Dropping the latch is what makes the next read resolve again.
    scope.reset();
    EXPECT_FALSE(t_latch.enabled());
}

TEST(SwitchRegistryTest, AViewOfTheSameNameHasItsOwnRuleAndLatch) {
    ScopedSwitchOverride name(t_latch, "x");
    EXPECT_TRUE(t_latch.enabled());          // Present
    EXPECT_FALSE(t_latch_first1.enabled());  // First1
    EXPECT_TRUE(t_latch_first1.info().view);
    EXPECT_FALSE(t_latch.info().view);
    EXPECT_STREQ(t_latch.info().name, t_latch_first1.info().name);
}

TEST(SwitchRegistryTest, OverridingANameDropsEveryLatchOfThatName) {
    {
        ScopedSwitchOverride name(t_latch, "x");
        EXPECT_FALSE(t_latch_first1.enabled());
        EXPECT_TRUE(t_latch_first1.resolved());
        // The override was given the owning row; its view follows.
        name.set("1");
        EXPECT_FALSE(t_latch_first1.resolved());
        EXPECT_TRUE(t_latch_first1.enabled());
        EXPECT_TRUE(t_latch.enabled());
        name.set(nullptr);
        EXPECT_FALSE(t_latch_first1.enabled());
        EXPECT_FALSE(t_latch.enabled());
        name.set("1");
        EXPECT_TRUE(t_latch_first1.enabled());
    }
    // Scope exit dropped both latches again, against the restored variable.
    EXPECT_FALSE(t_latch.resolved());
    EXPECT_FALSE(t_latch_first1.resolved());

    // Given the view, the owning row follows too.
    ScopedSwitchOverride view(t_latch_first1, "1");
    EXPECT_TRUE(t_latch.enabled());
    view.set(nullptr);
    EXPECT_FALSE(t_latch.resolved());
    EXPECT_FALSE(t_latch.enabled());

    // A switch with another name is left alone.
    ScopedSwitchOverride other(t_present, "1");
    EXPECT_TRUE(t_present.enabled());
    view.set("1");
    EXPECT_TRUE(t_present.resolved());
}

TEST(SwitchRegistryTest, OverrideRestoresTheEnvironmentAndDropsTheLatch) {
    ::setenv("VITREO_TEST_SW_PRESENT", "outer", 1);
    switches::test_seam::Access::reset(t_present);
    EXPECT_TRUE(t_present.enabled());
    {
        ScopedSwitchOverride scope(t_present, nullptr);
        EXPECT_EQ(std::getenv("VITREO_TEST_SW_PRESENT"), nullptr);
        EXPECT_FALSE(t_present.enabled());
    }
    EXPECT_STREQ(std::getenv("VITREO_TEST_SW_PRESENT"), "outer");
    EXPECT_FALSE(t_present.resolved());
    EXPECT_TRUE(t_present.enabled());

    ::unsetenv("VITREO_TEST_SW_PRESENT");
    {
        ScopedSwitchOverride scope(t_present, "1");
        EXPECT_TRUE(t_present.enabled());
    }
    EXPECT_EQ(std::getenv("VITREO_TEST_SW_PRESENT"), nullptr);
    EXPECT_FALSE(t_present.enabled());
    switches::test_seam::Access::reset(t_present);
}

TEST(SwitchRegistryTest, EveryCallNeverLatches) {
    ScopedSwitchOverride scope(t_every_call, nullptr);
    EXPECT_FALSE(t_every_call.latches());
    EXPECT_FALSE(t_every_call.enabled());
    ::setenv("VITREO_TEST_SW_EVERY_CALL", "1", 1);
    EXPECT_TRUE(t_every_call.enabled());
    EXPECT_TRUE(t_every_call.read_now());
    ::unsetenv("VITREO_TEST_SW_EVERY_CALL");
    EXPECT_FALSE(t_every_call.enabled());
    EXPECT_FALSE(t_every_call.resolved());

    ScopedSwitchOverride integer(t_live_integer, nullptr);
    EXPECT_EQ(t_live_integer.value_int(), 3);
    EXPECT_FALSE(t_live_integer.is_set());
    ::setenv("VITREO_TEST_SW_LIVE_INTEGER", "9", 1);
    EXPECT_EQ(t_live_integer.value_int(), 9);
    EXPECT_TRUE(t_live_integer.is_set());
    ::setenv("VITREO_TEST_SW_LIVE_INTEGER", "10", 1);
    EXPECT_EQ(t_live_integer.value_int(), 10);
    EXPECT_FALSE(t_live_integer.resolved());
}

TEST(SwitchRegistryTest, NamesTheProgramWritesNeverLatch) {
    ScopedSwitchOverride self(t_self_set, nullptr);
    EXPECT_FALSE(t_self_set.latches());
    EXPECT_FALSE(t_self_set.enabled());
    ::setenv("VITREO_TEST_SW_SELF_SET", "1", 1);
    EXPECT_TRUE(t_self_set.enabled());
    ::unsetenv("VITREO_TEST_SW_SELF_SET");
    EXPECT_FALSE(t_self_set.enabled());
    EXPECT_FALSE(t_self_set.resolved());
    t_self_set.resolve();  // a no-op for a switch that does not latch
    EXPECT_FALSE(t_self_set.resolved());

    ScopedSwitchOverride child(t_child_channel, nullptr);
    EXPECT_FALSE(t_child_channel.latches());
    EXPECT_EQ(t_child_channel.c_str(), nullptr);
    EXPECT_FALSE(t_child_channel.is_set());
    ::setenv("VITREO_TEST_SW_CHILD_CHANNEL", "a", 1);
    EXPECT_STREQ(t_child_channel.c_str(), "a");
    EXPECT_TRUE(t_child_channel.is_set());
    // Unlatched text is the environment's own, not a copy.
    EXPECT_EQ(t_child_channel.c_str(),
              static_cast<const char*>(std::getenv("VITREO_TEST_SW_CHILD_CHANNEL")));
    ::setenv("VITREO_TEST_SW_CHILD_CHANNEL", "b", 1);
    EXPECT_STREQ(t_child_channel.c_str(), "b");
    EXPECT_FALSE(t_child_channel.resolved());
}

TEST(SwitchRegistryTest, RegistrationResolvesStaticInitRowsOnly) {
    // The table's translation unit registered before main. Whatever the
    // environment held then is what the StaticInit row keeps.
    ASSERT_TRUE(t_static_init.resolved());
    const bool at_startup = t_static_init.enabled();
    const char* current = std::getenv("VITREO_TEST_SW_STATIC_INIT");
    const std::string saved = current != nullptr ? current : "";
    const bool was_set = current != nullptr;
    if (was_set) {
        ::unsetenv("VITREO_TEST_SW_STATIC_INIT");
    } else {
        ::setenv("VITREO_TEST_SW_STATIC_INIT", "1", 1);
    }
    EXPECT_EQ(t_static_init.enabled(), at_startup);
    EXPECT_EQ(t_static_init.read_now(), !was_set);
    if (was_set) {
        ::setenv("VITREO_TEST_SW_STATIC_INIT", saved.c_str(), 1);
    } else {
        ::unsetenv("VITREO_TEST_SW_STATIC_INIT");
    }

    // Nothing else reads this row, so it is still unresolved here.
    EXPECT_FALSE(t_untouched.resolved());
    (void)t_untouched.enabled();
    EXPECT_TRUE(t_untouched.resolved());
    switches::test_seam::Access::reset(t_untouched);
}

struct Listing {
    std::vector<std::string> ids;
    std::string static_init_line;
};

TEST(SwitchRegistryTest, EnumerationListsTheRegisteredTable) {
    Listing listing;
    switches::for_each(
        [](const switches::Switch& entry, const char* area, void* user) {
            if (std::string(area) != "tests/base/switch_registry") return;
            auto& out = *static_cast<Listing*>(user);
            out.ids.emplace_back(entry.info().id);
            if (&entry == &t_static_init) {
                out.static_init_line = switches::describe(entry, area);
            }
        },
        &listing);
    // Table order, every row once.
    ASSERT_FALSE(listing.ids.empty());
    EXPECT_EQ(listing.ids.front(), "t_present");
    EXPECT_EQ(listing.ids.back(), "t_plain_every");
    EXPECT_EQ(std::count(listing.ids.begin(), listing.ids.end(), "t_latch_first1"), 1);

    EXPECT_NE(listing.static_init_line.find("VITREO_TEST_SW_STATIC_INIT"),
              std::string::npos);
    EXPECT_NE(listing.static_init_line.find("id=t_static_init"), std::string::npos);
    EXPECT_NE(listing.static_init_line.find("static-init"), std::string::npos);
    EXPECT_NE(listing.static_init_line.find("latched"), std::string::npos);
    EXPECT_NE(listing.static_init_line.find("emitter"), std::string::npos);
}

// A unique path in the system temp directory that does not exist yet.
[[nodiscard]] std::string fresh_temp_path(const char* stem) {
    const char* dir = std::getenv("TMPDIR");
    std::string pattern = (dir != nullptr && dir[0] != '\0') ? dir : "/tmp";
    if (pattern.back() != '/') pattern += '/';
    pattern += stem;
    pattern += ".XXXXXX";
    const int fd = ::mkstemp(pattern.data());
    EXPECT_GE(fd, 0) << pattern;
    if (fd >= 0) ::close(fd);
    ::unlink(pattern.c_str());
    return pattern;
}

void write_file(const std::string& path, const char* text) {
    std::FILE* file = std::fopen(path.c_str(), "wb");
    ASSERT_NE(file, nullptr) << path;
    std::fputs(text, file);
    std::fclose(file);
}

TEST(SwitchRegistryTest, MarkerExistenceIsLatched) {
    ScopedMarkerPath marker(t_marker, fresh_temp_path("vitreo-switch-marker"));
    EXPECT_FALSE(t_marker.present());
    write_file(marker.path(), "");
    EXPECT_FALSE(t_marker.present());  // latched absent
    EXPECT_TRUE(t_marker.read_now());
    marker.reset();
    EXPECT_TRUE(t_marker.present());
    ::unlink(marker.path().c_str());
    EXPECT_TRUE(t_marker.present());  // latched present
    marker.reset();
    EXPECT_FALSE(t_marker.present());
}

TEST(SwitchRegistryTest, VariableOrMarkerFile) {
    ScopedSwitchOverride variable(t_or_marker, nullptr);
    ScopedMarkerPath marker(t_or_marker, fresh_temp_path("vitreo-switch-or"));
    EXPECT_FALSE(t_or_marker.enabled());

    write_file(marker.path(), "");
    marker.reset();
    EXPECT_TRUE(t_or_marker.enabled());  // the marker alone

    ::unlink(marker.path().c_str());
    variable.set("");
    EXPECT_TRUE(t_or_marker.enabled());  // the variable alone (Present)

    variable.set(nullptr);
    EXPECT_FALSE(t_or_marker.enabled());
}

TEST(SwitchRegistryTest, VariableOrPerProcessMarkerFile) {
    const char* progname = ::getprogname();
    ASSERT_NE(progname, nullptr);
    const std::string stem = fresh_temp_path("vitreo-switch-proc");
    const std::string format = stem + "-%s";
    const std::string file = stem + "-" + progname;

    ScopedSwitchOverride variable(t_or_progname, nullptr);
    ScopedMarkerPath marker(t_or_progname, format);
    EXPECT_FALSE(t_or_progname.enabled());

    // A marker for another process name does not count.
    write_file(stem + "-someone-else", "");
    marker.reset();
    EXPECT_FALSE(t_or_progname.enabled());
    ::unlink((stem + "-someone-else").c_str());

    write_file(file, "");
    marker.reset();
    EXPECT_TRUE(t_or_progname.enabled());
    ::unlink(file.c_str());

    variable.set("0");
    EXPECT_TRUE(t_or_progname.enabled());  // Present: any value
}

TEST(SwitchRegistryTest, DefaultOnWithAMarkerFile) {
    ScopedSwitchOverride variable(t_on_or_marker, nullptr);
    ScopedMarkerPath marker(t_on_or_marker, fresh_temp_path("vitreo-switch-on-or"));
    // Absent: the Default decides, and it is On without any marker.
    EXPECT_TRUE(t_on_or_marker.enabled());
    // Present and off by its rule: only the marker can turn it on.
    variable.set("0");
    EXPECT_FALSE(t_on_or_marker.enabled());
    write_file(marker.path(), "");
    variable.reset();
    EXPECT_TRUE(t_on_or_marker.enabled());
    ::unlink(marker.path().c_str());
    variable.reset();
    EXPECT_FALSE(t_on_or_marker.enabled());
    variable.set("1");
    EXPECT_TRUE(t_on_or_marker.enabled());
}

TEST(SwitchRegistryTest, VariableDecidesBeforeTheMarkerIsConsulted) {
    // The variable is checked first and, when it says on, the file system is
    // not asked. What a test can see of that: the result does not depend on
    // the marker, whether it is missing or its path cannot even be probed.
    ScopedSwitchOverride variable(t_or_marker, "1");
    {
        ScopedMarkerPath missing(t_or_marker, fresh_temp_path("vitreo-switch-first"));
        EXPECT_TRUE(t_or_marker.enabled());
        EXPECT_TRUE(t_or_marker.read_now());
    }
    {
        ScopedMarkerPath unusable(t_or_marker, std::string(5000, 'x'));
        EXPECT_TRUE(t_or_marker.enabled());
        // With the variable gone the same marker is consulted, and is absent.
        variable.set(nullptr);
        EXPECT_FALSE(t_or_marker.enabled());
    }
}

// ---- racing first reads ------------------------------------------------------

constexpr int kRaceThreads = 8;
constexpr int kRaceRounds = 100;

/// Run @p read on kRaceThreads threads released together; one result each.
template <typename T, typename Read>
[[nodiscard]] std::vector<T> race(Read read) {
    std::vector<T> seen(kRaceThreads);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(kRaceThreads);
    for (int i = 0; i < kRaceThreads; ++i) {
        threads.emplace_back([&, i] {
            ready.fetch_add(1, std::memory_order_relaxed);
            while (!go.load(std::memory_order_acquire)) {
            }
            seen[static_cast<usize>(i)] = read();
        });
    }
    while (ready.load(std::memory_order_relaxed) != kRaceThreads) {
        std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    for (std::thread& thread : threads) thread.join();
    return seen;
}

TEST(SwitchRegistryTest, RacingFirstReadsOfAFlagAgree) {
    ScopedSwitchOverride scope(t_race_flag, "1");
    for (int round = 0; round < kRaceRounds; ++round) {
        scope.set((round % 2) == 0 ? "1" : nullptr);
        const bool expected = (round % 2) == 0;
        for (int seen : race<int>([] { return t_race_flag.enabled() ? 1 : 0; })) {
            ASSERT_EQ(seen != 0, expected) << "round " << round;
        }
        ASSERT_TRUE(t_race_flag.resolved());
        ASSERT_EQ(t_race_flag.enabled(), expected);
    }
}

TEST(SwitchRegistryTest, RacingFirstReadsOfAnIntegerAgree) {
    ScopedSwitchOverride scope(t_race_integer, "17");
    for (int round = 0; round < kRaceRounds; ++round) {
        scope.reset();
        for (const switches::IntegerReading& seen :
             race<switches::IntegerReading>([] {
                 return switches::IntegerReading{t_race_integer.value(),
                                                 t_race_integer.is_set()};
             })) {
            ASSERT_EQ(seen.value, 17u) << "round " << round;
            ASSERT_TRUE(seen.is_set) << "round " << round;
        }
    }
}

TEST(SwitchRegistryTest, RacingFirstReadsWarnOnce) {
    // The function static this replaces printed its IGNORED line once.
    ScopedSwitchOverride scope(t_race_integer, "65");
    for (int round = 0; round < 25; ++round) {
        scope.reset();
        ::testing::internal::CaptureStderr();
        const std::vector<u64> seen =
            race<u64>([] { return t_race_integer.value(); });
        const std::string printed = ::testing::internal::GetCapturedStderr();
        for (u64 value : seen) ASSERT_EQ(value, 8u) << "round " << round;
        ASSERT_EQ(printed,
                  "[switch-race] VITREO_TEST_SW_RACE_INTEGER=65 IGNORED: "
                  "expected 1..64\n")
            << "round " << round;
    }
}

TEST(SwitchRegistryTest, RacingFirstReadsOfAStringShareOneCopy) {
    ScopedSwitchOverride scope(t_race_string, nullptr);
    for (int round = 0; round < kRaceRounds; ++round) {
        // A different length each round, so a reader that saw a pointer
        // before its bytes were written would show up as a wrong string.
        const std::string text = "race-" + std::string(static_cast<usize>(round), 'v') +
                                 std::to_string(round);
        scope.set(text.c_str());
        const std::vector<const char*> seen =
            race<const char*>([] { return t_race_string.c_str(); });
        for (const char* value : seen) {
            ASSERT_NE(value, nullptr) << "round " << round;
            ASSERT_EQ(std::string(value), text) << "round " << round;
            // Every thread adopted the one published copy.
            ASSERT_EQ(value, seen.front()) << "round " << round;
        }
        ASSERT_EQ(t_race_string.c_str(), seen.front());
        ASSERT_TRUE(t_race_string.is_set());
    }
    // Absent: every thread sees the Default (nullptr) and "not set".
    scope.set(nullptr);
    for (const char* value : race<const char*>([] { return t_race_string.c_str(); })) {
        EXPECT_EQ(value, nullptr);
    }
    EXPECT_FALSE(t_race_string.is_set());
}

TEST(SwitchRegistryTest, PolledMarkerFollowsTheFile) {
    ScopedMarkerPath marker(t_polled, fresh_temp_path("vitreo-switch-polled"));
    EXPECT_FALSE(t_polled.present());
    EXPECT_EQ(t_polled.contents(), "");
    const u64 before = t_polled.generation();

    write_file(marker.path(), "first");
    // Within the period (an hour for this row, so this never depends on how
    // long the test took) the file is not looked at again.
    EXPECT_FALSE(t_polled.present());
    EXPECT_FALSE(t_polled.present());
    marker.reset();  // what the period elapsing does: the next call probes
    EXPECT_TRUE(t_polled.present());
    EXPECT_EQ(t_polled.contents(), "first");
    EXPECT_EQ(t_polled.generation(), before + 1);

    marker.reset();  // same contents: no new generation
    EXPECT_TRUE(t_polled.present());
    EXPECT_EQ(t_polled.generation(), before + 1);

    write_file(marker.path(), "second");
    marker.reset();
    EXPECT_TRUE(t_polled.present());
    EXPECT_EQ(t_polled.contents(), "second");
    EXPECT_EQ(t_polled.generation(), before + 2);

    ::unlink(marker.path().c_str());
    marker.reset();
    EXPECT_FALSE(t_polled.present());
    EXPECT_EQ(t_polled.contents(), "");
    EXPECT_EQ(t_polled.generation(), before + 2);
    EXPECT_FALSE(t_polled.resolved());
}

}  // namespace
