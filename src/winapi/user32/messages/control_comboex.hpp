#pragma once
/// @file control_comboex.hpp
/// @brief The ComboBoxEx32 class's state (control_comboex.cpp).

#include <vitreo/common.hpp>

#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline user32 {

struct ComboExItem {
    std::optional<std::u16string> text = std::u16string{};  ///< nullopt: LPSTR_TEXTCALLBACK
    i32 image = 0, selected_image = 0, overlay = 0, indent = 0;  ///< -1: I_IMAGECALLBACK
    u64 lparam = 0;
    /// CBEN_GETDISPINFO answers for the callback fields.
    std::u16string shown_text;
    i32 shown_image = 0, shown_selected_image = 0;
    bool resolved = false;
};

struct ComboExModel {
    std::vector<ComboExItem> items;
    i32 cur_sel = -1;
    std::u16string edit_text;   ///< the edit item's text (iItem -1)
    i32 edit_image = -1;
    bool edit_changed = false;
    bool dropdown_list = false;
    bool unicode = true;
    bool dropped = false;
    u64 image_list = 0;
    u32 ex_style = 0;
    u32 limit = 0;
    i32 item_height = 17;
    u32 combo_hwnd = 0;
    u32 edit_hwnd = 0;
    u32 list_hwnd = 0;   ///< GetComboBoxInfo's hwndList (created on first ask)
};

} // namespace vitreo::winapi::user32
