// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_extension_activate.hpp
/// @brief MFCreateMediaExtensionActivate (mfidl.h): an IMFActivate for a
/// Windows Runtime media extension.
///
/// Learn (MFCreateMediaExtensionActivate, IMediaExtension::SetProperties)
/// and the winoracle recordings (mf_m7_probe / mf_m7_more_probe "ext(...)",
/// mf_m7_inventory_b_probe "ext activate"):
///  - a NULL class id is E_INVALIDARG; a riid the activate does not answer
///    E_NOINTERFACE with *ppv NULL;
///  - the configuration is asked for IPropertySet {8a43ed9f-...} and nothing
///    else is kept ("config qi={8a43ed9f-...} refs=1"); an IPropertySet is
///    kept and handed to the activated extension's
///    IMediaExtension::SetProperties (Learn);
///  - the attributes: MFT_PROCESS_LOCAL_Attribute 1 and {de106d30-...} the
///    class id string; it answers IMFActivate, IMFAttributes, IPersistStream
///    (not IMarshal, IInspectable, IMFTransform);
///  - ActivateObject is RoActivateInstance(class id) + QueryInterface(riid)
///    ("unknown class 80040154", "empty class id 80070057"); ShutdownObject
///    and DetachObject S_OK;
///  - IPersistStream: GetClassID {678da95c-1170-4dc9-a11f-35010586f2e5},
///    IsDirty S_FALSE, GetSizeMax S_OK 0, Save writes the attributes as
///    MFSerializeAttributesToStream does (u32 size + attribute blob) then 12
///    zero bytes, Load replaces them from that form (an empty stream
///    E_INVALIDARG).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mfplat {

class MfPlatManager;

/// MFCreateMediaExtensionActivate(szActivatableClassId, pConfiguration, riid, ppvObject).
[[nodiscard]] u32 mf_create_media_extension_activate(MfPlatManager& mgr, Marshaler& m, GuestAddr class_id,
                                                     GuestAddr configuration, GuestAddr riid, GuestAddr out);

}  // namespace vitreo::winapi::mfplat
