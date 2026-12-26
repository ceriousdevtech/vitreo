#include "hhctrl.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include <cstdio>

namespace vitreo::winapi::inline hhctrl {

// HtmlHelpA / HtmlHelpW -- return NULL (help not available)
static void stub_HtmlHelp(Marshaler& m) {
    VITREO_TRACE("[hhctrl] HtmlHelp: hwnd=0x%x file=0x%x cmd=0x%x -> NULL\n",
                 static_cast<u32>(m.arg(0)),
                 static_cast<u32>(m.arg(1)),
                 static_cast<u32>(m.arg(2)));
    m.set_return(0);
}

namespace {
constexpr ExportRow<void> kHhctrlExports[] = {
    // HtmlHelpA -- ordinal 14
    row<void, stub_HtmlHelp>("HtmlHelpA", 14, 16),  // 4 args: hwnd, file, cmd, data
    // HtmlHelpW -- ordinal 15
    row<void, stub_HtmlHelp>("HtmlHelpW", 15, 16),
};
}  // namespace

DllExports create_hhctrl_thunks() {
    DllExports exports;
    exports.entries.reserve(2);

    append_rows(exports, kHhctrlExports);

    return exports;
}

} // namespace vitreo::winapi::hhctrl
