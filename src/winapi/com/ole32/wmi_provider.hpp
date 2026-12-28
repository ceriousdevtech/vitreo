#pragma once
/// @file wmi_provider.hpp
/// @brief CLSID_WbemLocator (wbemprox.dll) and the objects it leads to:
/// IWbemLocator, IWbemServices, IEnumWbemClassObject, IWbemClassObject,
/// IWbemQualifierSet and the IClientSecurity a WMI proxy exposes, served
/// in-process by CoCreateInstance.
///
/// Contract: WbemCli.h (vtables and IIDs, wmi_interfaces_generated.inc), the
/// Learn pages of each method, and the Windows 11 recordings
/// tests/oracle_data/wmi_contract_probe{,.x86}.expected and
/// wmi_text_probe.expected. The data model and WQL live in wmi_model.hpp;
/// the instances each namespace holds come from the WmiInstancesProvider the
/// DLL registry installs (wmi_instances.cpp builds them from Vitreo's own
/// sources: the SMBIOS table, CPUID, DXGI, the registry, the capsule drives).

#include "winapi/com/ole32/com_core.hpp"
#include "winapi/com/ole32/wmi_model.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ole32 {

/// The instances of one namespace at the moment a query runs, and the
/// computer name (__SERVER). False when no source is installed.
struct WmiSnapshot {
    std::u16string server;
    std::vector<wmi::WmiInstance> instances;
};

/// Whether @p clsid is one of wbemprox.dll's locators: CLSID_WbemLocator,
/// CLSID_WbemAdministrativeLocator, CLSID_WbemAuthenticatedLocator or
/// CLSID_WbemUnauthenticatedLocator (WbemCli.h). Windows 11 gives the same
/// IWbemLocator for each: same contexts, same ConnectServer, same instances
/// (tools/oracle_probe/wmi_locator_classes_probe.c).
[[nodiscard]] bool is_wbem_locator_class(const Guid& clsid) noexcept;

/// CoCreateInstance of a locator class. @p claimed is false for any other CLSID.
[[nodiscard]] u32 wmi_co_create_instance(ComCoreManager& mgr, Marshaler& m, const Guid& clsid,
                                         const Guid& iid, GuestAddr outer, GuestAddr ppv,
                                         bool& claimed);

/// fastprox.dll's CLSID_WbemClassObject: a new empty class (what
/// GetObject(NULL) returns), for IUnknown or IWbemClassObject.
[[nodiscard]] u32 wmi_create_empty_class(ComCoreManager& mgr, Marshaler& m, const Guid& iid,
                                         GuestAddr ppv);

/// The object behind a guest IWbemClassObject this provider handed out, or
/// nullopt for any other pointer.
[[nodiscard]] std::optional<wmi::WmiObject> wmi_object_of(ComCoreManager& mgr, GuestAddr object);

enum class WmiInterface : u8 {
    WbemLocator,
    WbemServices,
    EnumWbemClassObject,
    WbemClassObject,
    WbemQualifierSet,
    ClientSecurity,
    Count,
};

/// One method by interface and vtable slot (argument 0 is `this`). Exported
/// through ole32's thunk table as Vitreo_<Interface>_<Method>; public so
/// tests can drive the objects.
[[nodiscard]] u32 wmi_method(ComCoreManager& mgr, Marshaler& m, WmiInterface iface, u32 slot);

void append_wmi_thunks(DllExports& exports, ComCoreManager& mgr);

} // namespace vitreo::winapi::ole32
