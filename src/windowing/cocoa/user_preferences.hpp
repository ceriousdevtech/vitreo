#pragma once

/// @file user_preferences.hpp
/// @brief The choices a user makes in Vitreo's own menus, kept for later
///        launches in ~/.vitreo/preferences: one key=value per line. A choice
///        made for one program has the program's file name in its key:
///        `key:program.exe=value`.

#include <string>

namespace vitreo::windowing {

/// The value of @p key; empty when there is none.
[[nodiscard]] std::string preference(const std::string& key);

/// Keep @p value for @p key; the other keys stay as they are.
void set_preference(const std::string& key, const std::string& value);

/// The program this process runs, by its Windows or macOS path. Its file name
/// counts, in any case. Set before the first window opens.
void set_preference_program(const std::string& path);

/// The same two for a choice that holds for this program alone. Without a
/// program there is no value, and none is kept.
[[nodiscard]] std::string program_preference(const std::string& key);
void set_program_preference(const std::string& key, const std::string& value);

}  // namespace vitreo::windowing
