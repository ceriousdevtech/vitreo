#pragma once
/// @file comctl32.hpp
/// @brief COMCTL32 common controls stubs

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "winapi/fwd.hpp"
#include "winapi/ui/comctl32/image_list.hpp"
#include <memory>

namespace vitreo::windowing {
class HwndManager;
using HWND = u32;
}

namespace vitreo::winapi::inline comctl32 {
class PropertySheetManager;
}

namespace vitreo::winapi::inline comctl32 {

/// Stub manager for COMCTL32 common controls APIs
class ComCtl32Manager {
public:
    using GuestCall = std::function<u64(
        GuestAddr, const u64*, usize, bool)>;

    ComCtl32Manager();
    ~ComCtl32Manager();
    ComCtl32Manager(const ComCtl32Manager&) = delete;
    ComCtl32Manager& operator=(const ComCtl32Manager&) = delete;

    /// Property sheets (prsht.h); see property_sheet.hpp.
    [[nodiscard]] PropertySheetManager& property_sheets() { return *m_property_sheets; }
    /// The guest exports the property-sheet frame calls (user32, kernel32,
    /// gdi32) are resolved through the thunk registry.
    void set_thunk_registry(ThunkRegistry* thunks);
    [[nodiscard]] const GuestCall& guest_call() const { return m_guest_call; }

    void set_resource_manager(ResourceManager* resource_mgr) {
        m_resource_mgr = resource_mgr;
    }
    void set_hwnd_manager(windowing::HwndManager* hwnd_mgr) {
        m_hwnd_mgr = hwnd_mgr;
    }

    /// TaskDialogIndirect -- commctrl.h. `config` points at a TASKDIALOGCONFIG
    /// in guest memory; the three optional out-parameters may each be null.
    /// @return HRESULT (S_OK, or E_INVALIDARG for a malformed config)
    [[nodiscard]] u32 task_dialog_indirect(Marshaler& m, GuestAddr config,
                                           GuestAddr out_button,
                                           GuestAddr out_radio,
                                           GuestAddr out_verification);
    void task_dialog_window_proc(Marshaler& m);

    /// TaskDialog -- the simple form, which commctrl.h documents as equivalent
    /// to TaskDialogIndirect with only the common buttons.
    [[nodiscard]] u32 task_dialog(Marshaler& m, GuestAddr title,
                                  GuestAddr instruction, GuestAddr content,
                                  u32 common_buttons, GuestAddr icon,
                                  GuestAddr out_button);
    /// Calls a window's own procedure once the subclass chain is done
    /// (hwnd, msg, wParam, lParam, procedure, is_64bit). USER32 supplies it:
    /// a dialog's procedure is the predefined dialog procedure around its
    /// DLGPROC. Without it the procedure is called as guest code.
    using WindowProcedureCall = std::function<u64(windowing::HWND, u32, u64, u64, GuestAddr, bool)>;
    void set_window_procedure_call(WindowProcedureCall call) { m_window_procedure_call = std::move(call); }
    void set_guest_call(GuestCall call) {
        m_guest_call = std::move(call);
    }

    /// Create an image list for another WinAPI subsystem (shell32's system
    /// image lists, the toolbar's TB_ADDBITMAP list).
    [[nodiscard]] u32 create_image_list(i32 cx, i32 cy, u32 flags,
                                        i32 initial, i32 grow) {
        return m_image_store.create(cx, cy, flags, initial, grow);
    }
    [[nodiscard]] ImageListStore& image_lists() { return m_image_store; }
    [[nodiscard]] const ImageListStore& image_lists() const { return m_image_store; }
    void set_gdi_manager(GdiManager* gdi) { m_gdi = gdi; }
    /// The toolbar class's exact button size, which CreateToolbarEx sets
    /// from dxButton/dyButton without TB_SETBUTTONSIZE's bitmap clamp.
    using ToolbarExactButtonSize = std::function<void(windowing::HWND, i32, i32)>;
    void set_toolbar_exact_button_size(ToolbarExactButtonSize f) { m_toolbar_exact_button_size = std::move(f); }
    /// GetSysColor (user32) for COLOR_HIGHLIGHT blends.
    void set_sys_color(std::function<u32(u32)> sys_color) { m_sys_color = std::move(sys_color); }

    /// InitCommonControls -- no-op (ordinal #17)
    void impl_InitCommonControls(Marshaler& m) const;
    /// InitCommonControlsEx -- logs ICC flags, returns TRUE
    void impl_InitCommonControlsEx(Marshaler& m);

    /// The icon size of a live image list (ImageList_GetIconSize's answer).
    [[nodiscard]] bool image_list_size(u64 himl, i32& cx, i32& cy) const {
        return m_image_store.icon_size(static_cast<u32>(himl), cx, cy);
    }

    // ImageList_* (image_list_exports.cpp).
    void impl_ImageList_Create(Marshaler& m);
    void impl_ImageList_Destroy(Marshaler& m);
    void impl_ImageList_Add(Marshaler& m);
    void impl_ImageList_AddMasked(Marshaler& m);
    void impl_ImageList_Replace(Marshaler& m);
    void impl_ImageList_ReplaceIcon(Marshaler& m);
    void impl_ImageList_Remove(Marshaler& m);
    void impl_ImageList_GetImageCount(Marshaler& m);
    void impl_ImageList_SetImageCount(Marshaler& m);
    void impl_ImageList_GetIconSize(Marshaler& m);
    void impl_ImageList_SetIconSize(Marshaler& m);
    void impl_ImageList_SetBkColor(Marshaler& m);
    void impl_ImageList_GetBkColor(Marshaler& m);
    void impl_ImageList_SetOverlayImage(Marshaler& m);
    void impl_ImageList_Duplicate(Marshaler& m);
    void impl_ImageList_Copy(Marshaler& m);
    void impl_ImageList_Merge(Marshaler& m);
    void impl_ImageList_GetImageInfo(Marshaler& m);
    void impl_ImageList_GetIcon(Marshaler& m);
    void impl_ImageList_Draw(Marshaler& m);
    void impl_ImageList_DrawEx(Marshaler& m);
    void impl_ImageList_DrawIndirect(Marshaler& m);
    void impl_ImageList_LoadImageW(Marshaler& m);
    void impl_ImageList_LoadImageA(Marshaler& m);
    void impl_ImageList_Drag(Marshaler& m, const char* name);
    // ImageList_Write / ImageList_Read / ImageList_GetDragImage
    // (image_list_stream.cpp).
    void impl_ImageList_Write(Marshaler& m);
    void impl_ImageList_Read(Marshaler& m);
    void impl_ImageList_GetDragImage(Marshaler& m);
    struct GuestStream;

    /// Shared cores (also used by the system image list and the toolbar).
    [[nodiscard]] i32 image_list_add_bitmap(u32 himl, u32 hbm, u32 hbm_mask);
    [[nodiscard]] i32 image_list_add_masked(u32 himl, u32 hbm, u32 key);
    [[nodiscard]] i32 image_list_replace_icon(u32 himl, i32 index, u32 hicon);
    /// ImageList_GetIcon: the image as an HICON, with the overlay
    /// INDEXTOOVERLAYMASK(n) in @p flags selects drawn on top.
    [[nodiscard]] u32 image_list_get_icon(u32 himl, i32 index, u32 flags = 0);
    bool image_list_draw(u32 himl, i32 index, u32 hdc, i32 x, i32 y, i32 dx, i32 dy,
                         u32 bk, u32 fg, u32 style);

    // CreateToolbarEx / CreateStatusWindowW/A (common_bars.cpp).
    void impl_CreateToolbarEx(Marshaler& m);
    void impl_CreateStatusWindow(Marshaler& m, bool ansi);
    void impl_DrawStatusText(Marshaler& m, bool ansi);

    /// DllGetVersion -- fills DLLVERSIONINFO and returns S_OK
    void impl_DllGetVersion(Marshaler& m);

    /// LoadIconMetric -- loads a module/system icon at a standard metric.
    void impl_LoadIconMetric(Marshaler& m);

    /// Install or update a window subclass callback.
    [[nodiscard]] bool set_window_subclass(
        windowing::HWND hwnd, GuestAddr proc, u64 id, u64 ref_data);

    /// Remove a window subclass callback identified by (proc, id).
    [[nodiscard]] bool remove_window_subclass(
        windowing::HWND hwnd, GuestAddr proc, u64 id);

    /// Retrieve the reference data for a window subclass callback.
    [[nodiscard]] bool get_window_subclass(
        windowing::HWND hwnd, GuestAddr proc, u64 id, u64& ref_data) const;

    /// Dispatch through the comctl32 subclass chain and then the original
    /// window procedure. This is the shared path used by DispatchMessage,
    /// SendMessage, and synchronous creation/destruction messages.
    [[nodiscard]] u64 dispatch_window_message(
        windowing::HWND hwnd, u32 msg, u64 w_param, u64 l_param,
        GuestAddr original_wndproc, bool is_64bit);

    void impl_SetWindowSubclass(Marshaler& m);
    void impl_GetWindowSubclass(Marshaler& m);
    void impl_RemoveWindowSubclass(Marshaler& m);
    void impl_DefSubclassProc(Marshaler& m);

private:
    struct SubclassEntry {
        GuestAddr proc = 0;
        u64 id = 0;
        u64 ref_data = 0;
    };

    struct SubclassKey {
        GuestAddr proc = 0;
        u64 id = 0;
    };

    struct DispatchFrame {
        ComCtl32Manager* manager = nullptr;
        windowing::HWND hwnd = 0;
        GuestAddr original_wndproc = 0;
        bool is_64bit = false;
        std::vector<SubclassKey> order;
        usize next = 0;
    };

    [[nodiscard]] bool is_calling_thread_owner(windowing::HWND hwnd) const;
    [[nodiscard]] bool find_subclass(
        windowing::HWND hwnd, const SubclassKey& key,
        SubclassEntry& entry) const;
    [[nodiscard]] u64 invoke_next(
        DispatchFrame& frame, windowing::HWND hwnd, u32 msg,
        u64 w_param, u64 l_param);

    static thread_local std::vector<DispatchFrame*> s_dispatch_stack;

    std::unique_ptr<PropertySheetManager> m_property_sheets;
    ResourceManager* m_resource_mgr = nullptr;
    windowing::HwndManager* m_hwnd_mgr = nullptr;
    GuestCall m_guest_call;
    WindowProcedureCall m_window_procedure_call;
    mutable std::mutex m_subclass_mutex;
    std::unordered_map<windowing::HWND, std::vector<SubclassEntry>>
        m_subclasses;
    ImageListStore m_image_store;
    GdiManager* m_gdi = nullptr;
    ThunkRegistry* m_thunks = nullptr;
    std::function<u32(u32)> m_sys_color;
    ToolbarExactButtonSize m_toolbar_exact_button_size;
    struct InfoBitmaps { u32 image = 0; u32 mask = 0; u64 generation = 0; };
    std::mutex m_info_mutex;
    std::unordered_map<u32, InfoBitmaps> m_info_bitmaps;

    bool bitmap_pixels(u32 hbm, i32& width, i32& height, std::vector<u8>& rgba, bool& alpha);
    bool blacken_bitmap_pixels(u32 hbm, const std::vector<u8>& mask, i32 width, i32 height);
    u32 image_list_info_bitmaps(u32 himl, u32& mask_bitmap);
    void image_list_load_image(Marshaler& m, bool ansi);
};

// Standard USER32 services used when no legacy flat-scroll state exists.
struct FlatScrollHandlers {
    ApiHandler get_pos, set_pos, get_info, get_range, set_range, enable, show;
};

DllExports create_comctl32_thunks(ComCtl32Manager& mgr, ApiHandler track_mouse = {},
                                    ApiHandler set_scroll_info = {},
                                    FlatScrollHandlers scroll = {});

} // namespace vitreo::winapi::comctl32
