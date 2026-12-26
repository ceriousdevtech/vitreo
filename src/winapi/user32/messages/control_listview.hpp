#pragma once
/// @file control_listview.hpp
/// @brief The SysListView32 class's state (comctl32 v6), which every LVM_*
/// answer comes from; AppKit presents it as an NSTableView.
///
/// Contract: Learn "List-View Control Reference" (LVM_*, LVITEM, LVCOLUMN,
/// LVFINDINFO, LVN_*/NM_* notifications, LVS_*/LVS_EX_* styles).

#include <vitreo/common.hpp>

#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline user32 {

namespace lv {
inline constexpr u32 LVS_ICON = 0, LVS_REPORT = 1, LVS_SMALLICON = 2, LVS_LIST = 3, LVS_TYPEMASK = 3,
                     LVS_SINGLESEL = 0x4, LVS_SHOWSELALWAYS = 0x8, LVS_SORTASCENDING = 0x10,
                     LVS_SORTDESCENDING = 0x20, LVS_SHAREIMAGELISTS = 0x40, LVS_NOLABELWRAP = 0x80,
                     LVS_AUTOARRANGE = 0x100, LVS_EDITLABELS = 0x200, LVS_OWNERDRAWFIXED = 0x400,
                     LVS_OWNERDATA = 0x1000, LVS_NOSCROLL = 0x2000, LVS_NOCOLUMNHEADER = 0x4000,
                     LVS_NOSORTHEADER = 0x8000;
inline constexpr u32 LVS_EX_GRIDLINES = 0x1, LVS_EX_CHECKBOXES = 0x4, LVS_EX_HEADERDRAGDROP = 0x10,
                     LVS_EX_FULLROWSELECT = 0x20, LVS_EX_ONECLICKACTIVATE = 0x40,
                     LVS_EX_TWOCLICKACTIVATE = 0x80, LVS_EX_LABELTIP = 0x4000,
                     LVS_EX_DOUBLEBUFFER = 0x10000;
inline constexpr u32 LVIS_FOCUSED = 0x1, LVIS_SELECTED = 0x2, LVIS_CUT = 0x4, LVIS_DROPHILITED = 0x8,
                     LVIS_OVERLAYMASK = 0xF00, LVIS_STATEIMAGEMASK = 0xF000;
inline constexpr i32 I_IMAGECALLBACK = -1, I_IMAGENONE = -2;
} // namespace lv

struct ListViewColumn {
    u32 fmt = 0;
    i32 cx = 0;
    std::u16string text;
    i32 subitem = 0;
    i32 image = 0;
    i32 order = 0;
    i32 cx_min = 0, cx_default = 0, cx_ideal = 0;
};

struct ListViewItem {
    /// Per subitem: the stored text; nullopt = LPSTR_TEXTCALLBACK.
    std::vector<std::optional<std::u16string>> text;
    i32 image = 0;            ///< I_IMAGECALLBACK asks the parent
    u32 state = 0;            ///< LVIS_*
    u64 lparam = 0;
    i32 indent = 0;
    /// Resolved display text per subitem (callback answers), and whether
    /// it is current.
    std::vector<std::u16string> shown;
    i32 shown_image = -1;
    bool resolved = false;
};

struct ListViewModel {
    std::vector<ListViewColumn> columns;
    std::vector<ListViewItem> items;  ///< empty for LVS_OWNERDATA
    i32 owner_data_count = 0;          ///< LVS_OWNERDATA item count
    std::vector<u32> owner_data_state; ///< LVS_OWNERDATA selection/focus state per item
    u64 image_lists[3]{};              ///< LVSIL_NORMAL, SMALL, STATE
    u32 ex_style = 0;
    u32 callback_mask = 0;
    u32 bk_color = 0x00FFFFFFu, text_color = 0, text_bk_color = 0x00FFFFFFu;
    i32 selection_mark = -1;
    i32 hot_item = -1;
    i32 top_index = 0;
    i32 visible_rows = 0;
    i32 row_height = 19;
    i32 header_height = 24;
    i32 view = -1;                     ///< LVM_SETVIEW (-1: from the window style)
    i32 version = 6;
    bool unicode = true;
    i32 selected_column = -1;
    u32 hover_time = 0xFFFFFFFFu;
    u64 tooltips = 0;
    u32 header_hwnd = 0;               ///< LVM_GETHEADER's SysHeader32
    u32 work_areas = 0;
    bool structure_dirty = true;       ///< columns/count changed: re-present
    bool rows_dirty = true;            ///< item data changed: re-resolve
    u64 presented_image_generation = ~0ull;

    [[nodiscard]] i32 count() const;
    [[nodiscard]] bool owner_data() const { return owner_data_flag; }
    bool owner_data_flag = false;
    [[nodiscard]] u32 item_state(i32 i) const;
    void set_item_state(i32 i, u32 state);
    [[nodiscard]] i32 column_count() const { return static_cast<i32>(columns.size()); }
};

/// LVM_GETNEXTITEM's search (LVNI_* flags) over the model.
[[nodiscard]] i32 listview_next_item(const ListViewModel& model, i32 start, u32 flags);

} // namespace vitreo::winapi::user32
