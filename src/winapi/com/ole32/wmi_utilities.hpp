// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file wmi_utilities.hpp
/// @brief The WMI client classes outside the locator: wmiutils.dll's
///        WbemDefPath (IWbemPath, IWbemPathKeyList) and WbemStatusCodeText
///        (IWbemStatusCodeText), fastprox.dll's WbemContext (IWbemContext),
///        WbemClassObject and WbemObjectTextSrc (IWbemObjectTextSrc), and the
///        DllGetClassObject of wmiutils.dll, wbemprox.dll and fastprox.dll
///        that serves them (and wbemprox's WbemLocator, wmi_provider.hpp) to
///        CoGetClassObject / CoCreateInstance through their InprocServer32
///        registrations (capsule/registry/init_defaults_wmi.cpp).
///
/// Contract: wmiutils.h / WbemCli.h (vtables, IIDs, flags), the Learn pages
/// of each method, and the Windows 11 recordings
/// tests/oracle_data/wmi_path_probe{,.x86}.expected
/// (tools/oracle_probe/wmi_path_probe.c). The path grammar is wmi_path.hpp.

#include "winapi/com/ole32/com_core.hpp"
#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline ole32 {

enum class WmiServerDll : u8 { Wbemprox, Wmiutils, Fastprox };

/// The export table of wbemprox.dll / wmiutils.dll / fastprox.dll:
/// DllGetClassObject for the classes that DLL registers, DllCanUnloadNow.
[[nodiscard]] DllExports create_wmi_server_thunks(ComCoreManager& mgr, WmiServerDll dll);

/// The objects' methods, exported through ole32's thunk table as
/// Vitreo_WmiUtil_<Interface>_<Method>.
void append_wmi_utility_thunks(DllExports& exports, ComCoreManager& mgr);

/// The IWbemStatusCodeText texts (exposed for tests): GetErrorCodeText's
/// message without its line break, or nullopt when there is none, and
/// GetFacilityCodeText's facility name.
[[nodiscard]] std::optional<std::u16string> wmi_status_message(u32 code);
[[nodiscard]] std::u16string wmi_facility_name(u32 code);

} // namespace vitreo::winapi::ole32
