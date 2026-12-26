#pragma once

/// @file user_preferences.hpp
/// @brief The choices a user makes in Vitreo's own menus, kept for later
///        launches in ~/.vitreo/preferences: one key=value per line.

#include <string>

namespace vitreo::windowing {

/// The value of @p key; empty when there is none.
[[nodiscard]] std::string preference(const std::string& key);

/// Keep @p value for @p key; the other keys stay as they are.
void set_preference(const std::string& key, const std::string& value);

}  // namespace vitreo::windowing
