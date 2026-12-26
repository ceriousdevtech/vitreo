#pragma once

/// @file gdi32_char_placement.hpp
/// @brief GetFontLanguageInfo / GetCharacterPlacement (gdi32_char_placement.cpp).

#include "winapi/graphics/gdi32/gdi32.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline gdi32 {

/// GetFontLanguageInfo's flags for a realised face.
[[nodiscard]] u32 font_language_info(const GdiManager::TextFace& face);

/// GetCharacterPlacement's layout of the first @p limit units of @p text.
struct CharacterPlacement {
    usize units = 0;               ///< units laid out (0: nothing fit)
    usize fit_units = 0;           ///< nMaxFit
    std::vector<u32> order;        ///< per unit: its glyph
    std::vector<i32> caret;        ///< per unit: pen position before it
    std::vector<u16> glyphs;       ///< per glyph
    std::vector<i32> dx;           ///< per glyph, kerned
    i32 width = 0, height = 0;
};
/// nullopt with @p error (ERROR_INVALID_PARAMETER, or ERROR_NOT_SUPPORTED
/// for text that needs Uniscribe shaping or justification).
[[nodiscard]] std::optional<CharacterPlacement> place_characters(
    GdiManager& mgr, Handle hdc, const std::u16string& text, i32 max_extent, u32 flags,
    usize limit, u32& error);

} // namespace vitreo::winapi::gdi32
