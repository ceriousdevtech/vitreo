// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file drag_drop_helper.hpp
/// @brief CLSID_DragDropHelper (shell32's drag-image manager):
/// IDragSourceHelper / IDragSourceHelper2, IDropTargetHelper and
/// IInitializeWithWindow, served by CoCreateInstance.
///
/// Contract: shobjidl_core.h / ShObjIdl.h, Learn (IDragSourceHelper,
/// IDragSourceHelper2, IDropTargetHelper, IInitializeWithWindow) and the
/// Windows 11 x86/x64 measurements in
/// tests/oracle_data/drag_drop_helper_probe{32,64}.expected
/// (tools/oracle_probe/drag_drop_helper_probe.c).

#include "winapi/com/ole32/com_core.hpp"
#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline ole32 {

[[nodiscard]] bool drag_drop_helper_is_clsid(const Guid& clsid);

/// CoCreateInstance(CLSID_DragDropHelper). @p claimed is false for any other
/// CLSID (the return value is then meaningless).
[[nodiscard]] u32 drag_drop_helper_co_create_instance(ComCoreManager& mgr, Marshaler& m,
                                                      const Guid& clsid, const Guid& iid,
                                                      GuestAddr outer, GuestAddr ppv,
                                                      bool& claimed);

/// The object's three interfaces (identities A, B, C in the probe).
enum class DragDropHelperInterface : u8 { SourceHelper, TargetHelper, InitializeWithWindow };

/// One method by vtable slot (argument 0 is `this`). Exported through ole32's
/// thunk table as Vitreo_DragDropHelper_<Interface>_<Method>; public so tests
/// can drive the object.
[[nodiscard]] u32 drag_drop_helper_method(ComCoreManager& mgr, Marshaler& m,
                                          DragDropHelperInterface iface, u32 slot);

void append_drag_drop_helper_thunks(DllExports& exports, ComCoreManager& mgr);

/// One pixel of the "DragImageBits" block from one 32bpp BGRA pixel of the
/// source bitmap (measured, drag_drop_helper_probe ifb_alpha_ramp / px_*):
/// RGB equal to @p color_key (a COLORREF; CLR_NONE 0xFFFFFFFF never matches)
/// is 0; alpha 0 means opaque unless RGB is 0 (then 0); then
/// A' = A*3/4 and C' = (C*A' + 255) >> 8.
[[nodiscard]] u32 drag_image_pixel(u32 bgra, u32 color_key);

} // namespace vitreo::winapi::ole32
