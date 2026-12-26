#pragma once
/// @file system_device_enum.hpp
/// @brief CLSID_SystemDeviceEnum (devenum.dll): ICreateDevEnum, IEnumMoniker
/// and the device monikers (IMoniker + IPropertyBag + IParseDisplayName),
/// served by CoCreateInstance.
///
/// Contract: strmif.h / objidl.h / oaidl.h, Learn "ICreateDevEnum" and the
/// Windows 11 measurements in tools/oracle_probe/devenum_probe*.expected,
/// devenum_bag_probe*.expected and dxdiag_devenum_edge_probe*.expected.

#include "winapi/com/ole32/com_core.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <string>

namespace vitreo::winapi::inline ole32 {

[[nodiscard]] bool devenum_is_system_device_enum_clsid(const Guid& clsid);

/// CoCreateInstance(CLSID_SystemDeviceEnum). @p claimed is false for any
/// other CLSID (the return value is then meaningless).
[[nodiscard]] u32 devenum_co_create_instance(ComCoreManager& mgr, Marshaler& m,
                                             const Guid& clsid, const Guid& iid,
                                             GuestAddr outer, GuestAddr ppv, bool& claimed);

/// Method entry points by interface and vtable slot (argument 0 is `this`),
/// exported through ole32's thunk table as Vitreo_<Interface>_<Method>.
enum class DevEnumInterface : u8 {
    ICreateDevEnum,
    IEnumMoniker,
    IMoniker,
    IPropertyBag,
    IParseDisplayName,
};
[[nodiscard]] u32 devenum_method(ComCoreManager& mgr, Marshaler& m, DevEnumInterface iface,
                                 u32 slot);

void append_devenum_thunks(DllExports& exports, ComCoreManager& mgr);

/// Host-side IUnknown::AddRef / Release on one of devenum's objects (the
/// ICreateDevEnum, an enumerator or a device moniker, any of its interface
/// pointers) for host components that hold them (the filter mapper). 0 for a
/// pointer that is not a devenum object.
u32 devenum_add_ref(ComCoreManager& mgr, GuestAddr iface);
u32 devenum_release(ComCoreManager& mgr, GuestAddr iface);

/// The registry key a device moniker's property bag is (@p iface is any of
/// the moniker's interface pointers); false for anything else.
[[nodiscard]] bool devenum_moniker_registry_key(ComCoreManager& mgr, GuestAddr iface,
                                                u64& root, std::wstring& key_path);

/// The device moniker a "@device:" / "device:" display name names
/// (MkParseDisplayName, and IParseDisplayName::ParseDisplayName of
/// CLSID_CDeviceMoniker): "<prefix>sw:{category}\\<instance>" and
/// "<prefix>cm:{category}\\<name>" name the registry key the property bag
/// reads, whether or not it exists (measured: a never-registered instance
/// parses); the display name is @p text as given and @p eaten all of it.
/// MK_E_SYNTAX for anything else.
[[nodiscard]] u32 devenum_parse_display_name(ComCoreManager& mgr, Marshaler& m, std::u16string_view text,
                                             u32& eaten, GuestAddr& moniker);

} // namespace vitreo::winapi::ole32
