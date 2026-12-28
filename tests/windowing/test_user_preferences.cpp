/// @file test_user_preferences.cpp
/// @brief ~/.vitreo/preferences: what the user chose for all programs and for
///        one, in a home folder of the test's own.

#include <gtest/gtest.h>
#include "windowing/cocoa/user_preferences.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

using namespace vitreo::windowing;

namespace {

class UserPreferences : public ::testing::Test {
protected:
    void SetUp() override {
        std::string folder = (std::filesystem::temp_directory_path() / "vitreo-preferences-XXXXXX").string();
        ASSERT_NE(::mkdtemp(folder.data()), nullptr);
        m_home = folder;
        if (const char* home = std::getenv("HOME")) m_real_home = home;
        ::setenv("HOME", folder.c_str(), 1);
    }
    void TearDown() override {
        set_preference_program("");
        ::setenv("HOME", m_real_home.c_str(), 1);
        if (!m_home.empty()) std::filesystem::remove_all(m_home);
    }
    [[nodiscard]] std::string file() const {
        std::ifstream in(m_home / ".vitreo" / "preferences");
        return {std::istreambuf_iterator<char>(in), {}};
    }

    std::filesystem::path m_home;
    std::string m_real_home;
};

TEST_F(UserPreferences, AChoiceForOneProgramHoldsForThatProgramAlone) {
    set_preference("perf_overlay", "compact");
    set_preference_program("C:\\Games\\Some Game\\Game.EXE");
    EXPECT_EQ(program_preference("frame_generation"), "");
    set_program_preference("frame_generation", "1");
    EXPECT_EQ(program_preference("frame_generation"), "1");
    EXPECT_EQ(preference("frame_generation"), "") << "not for all";
    EXPECT_EQ(file(), "frame_generation:game.exe=1\nperf_overlay=compact\n");

    set_preference_program("C:\\Games\\Other.exe");
    EXPECT_EQ(program_preference("frame_generation"), "");
    set_program_preference("frame_generation", "0");
    // The same program from another folder, or by its macOS path.
    set_preference_program("/Users/someone/drive_c/moved/GAME.exe");
    EXPECT_EQ(program_preference("frame_generation"), "1");
    set_program_preference("frame_generation", "0");
    EXPECT_EQ(file(), "frame_generation:game.exe=0\nframe_generation:other.exe=0\nperf_overlay=compact\n");
}

// What a user writes by hand is read the same way.
TEST_F(UserPreferences, ALineWrittenByHandCounts) {
    std::filesystem::create_directory(m_home / ".vitreo");
    std::ofstream(m_home / ".vitreo" / "preferences") << "# my own\nframe_generation:game.exe=1\n";
    set_preference_program("Z:\\game.exe");
    EXPECT_EQ(program_preference("frame_generation"), "1");
}

TEST_F(UserPreferences, WithoutAProgramNothingIsKept) {
    set_preference_program("");
    set_program_preference("frame_generation", "1");
    EXPECT_EQ(program_preference("frame_generation"), "");
    EXPECT_EQ(file(), "");
}

// A name must not end the key early or start a line of its own.
TEST_F(UserPreferences, UnusualProgramNames) {
    set_preference_program("C:\\a=b\nc.exe");
    set_program_preference("frame_generation", "1");
    EXPECT_EQ(program_preference("frame_generation"), "1");
    EXPECT_EQ(file(), "frame_generation:a_b_c.exe=1\n");
}

}  // namespace
