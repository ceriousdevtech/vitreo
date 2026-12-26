// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file property_sheet.hpp
/// @brief comctl32 property sheets and wizards (prsht.h): CreatePropertySheetPage{A,W},
/// DestroyPropertySheetPage, PropertySheet{A,W}, the PSM_* messages and the
/// PSN_* / PSPCB_* / PSCB_* callbacks.
///
/// The sheet frame is an ordinary Win32 dialog (#32770) built from the frame
/// DLGTEMPLATE Windows hands to PSCB_PRECREATE, created through the guest's
/// user32 CreateDialogIndirectParamW with the internal dialog procedure
/// VitreoPropSheetFrameProc. Each page is the caller's own dialog, created as
/// a DS_CONTROL child of the frame through CreateDialogIndirectParam{A,W}.
/// Every window, resource, memory and GDI operation goes through the
/// guest-visible user32 / kernel32 / gdi32 exports, the way comctl32 itself
/// calls them, so hooks, subclasses and the dialog manager behave as for any
/// other dialog.
///
/// Contract: Microsoft Learn (PropertySheet, CreatePropertySheetPage,
/// DestroyPropertySheetPage, PROPSHEETHEADER, PROPSHEETPAGE, PropSheetProc,
/// PropSheetPageProc, every PSM_* message and PSN_* notification, "Property
/// Sheets", "Wizards"); prsht.h / CommCtrl.h 10.0.26100.0 through
/// prsht_contract.hpp; and, for what Learn leaves out (frame template and
/// geometry, control ids, notification order, PSM_* return values, result
/// codes), tools/oracle_probe/propsheet_frame_probe.c recorded in
/// tests/oracle_data/propsheet_frame_probe{32,64}.expected.
///
/// Known gaps (each logs `[vitreo] UNIMPLEMENTED comctl32!...` once):
///  * PSH_AEROWIZARD: Windows builds that frame from DirectUI (a single
///    DirectUIHWND child); Vitreo has no DirectUI, so PropertySheet fails
///    with -1 for it.
///  * PSN_GETOBJECT is never sent: Vitreo pages are not OLE drop targets.
///  * PSP_USEFUSIONCONTEXT activates hActCtx around the page's creation only,
///    not around each later call of its dialog procedure.

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace vitreo::winapi::inline comctl32 {

class ComCtl32Manager;

class PropertySheetManager {
public:
    explicit PropertySheetManager(ComCtl32Manager& owner) : owner_(owner) {}
    ~PropertySheetManager();

    void set_thunk_registry(ThunkRegistry* thunks) { thunks_ = thunks; }

    /// HPROPSHEETPAGE CreatePropertySheetPage{A,W}(LPCPROPSHEETPAGE)
    void impl_CreatePropertySheetPage(Marshaler& m, bool wide);
    /// BOOL DestroyPropertySheetPage(HPROPSHEETPAGE)
    void impl_DestroyPropertySheetPage(Marshaler& m);
    /// INT_PTR PropertySheet{A,W}(LPCPROPSHEETHEADER)
    void impl_PropertySheet(Marshaler& m, bool wide);
    /// The frame's DLGPROC (internal export VitreoPropSheetFrameProc).
    void impl_FrameProc(Marshaler& m);
    /// SUBCLASSPROC for Wizard97 exterior pages (internal export
    /// VitreoPropSheetPageSubclassProc): paints the watermark background.
    void impl_PageSubclassProc(Marshaler& m);

    struct Page;
    struct Sheet;

private:
    friend struct SheetOps;
    friend struct SheetImpl;
    ComCtl32Manager& owner_;
    ThunkRegistry* thunks_ = nullptr;
    std::mutex mutex_;
    std::map<GuestAddr, std::shared_ptr<Page>> pages_;   // by HPROPSHEETPAGE
    std::map<u64, std::shared_ptr<Sheet>> pending_;      // by creation cookie
    std::map<u32, std::shared_ptr<Sheet>> sheets_;       // by frame HWND
    std::map<u32, std::shared_ptr<Sheet>> exterior_;     // subclassed page HWND -> sheet
    u64 next_cookie_ = 1;
};

/// The frame DLGTEMPLATE (as PSCB_PRECREATE sees it) for a sheet with these
/// PSH_* flags: the property-sheet or wizard template measured on Windows
/// (propsheet_frame_probe "tmpl" lines).
[[nodiscard]] std::vector<u8> property_sheet_frame_template(u32 psh_flags);

}  // namespace vitreo::winapi::comctl32
