// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file evr_class_factory.hpp
/// @brief evr.dll's COM classes (uuids.h CLSID_MFVideoMixer9,
/// CLSID_MFVideoPresenter9, CLSID_EVRTearlessWindowPresenter9,
/// CLSID_EVRPlaybackPipelineOptimizer): the class objects DllGetClassObject
/// serves and CoCreateInstance reaches, replaying
/// tests/oracle_data/mf_m6_session_probe{64,32}.expected "== Class factories"
/// and "== Class factories no display device". Staged for M7 (design
/// section 8): reached from ctest only. M7 wiring: evr.dll's
/// DllGetClassObject (today add_com_server_exports' refusal; it is not in
/// evr.lib, so no staged table carries it) calls mf_evr_dll_get_class_object,
/// and the capsule registry gets the InprocServer32 keys mf_evr_class_server
/// names.

#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline evr {

/// The InprocServer32 file name registered for @p clsid (recorded
/// "cf <class> InprocServer32: evr.dll"), or null for a class evr.dll does
/// not serve.
[[nodiscard]] const char* mf_evr_class_server(const MfGuid& clsid);

/// evr.dll DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv):
/// an IClassFactory (or any interface it answers) for one of the four
/// classes into *ppv; CLASS_E_CLASSNOTAVAILABLE with *ppv NULL for every
/// other CLSID; Learn E_INVALIDARG for a NULL argument (*ppv NULLed first).
[[nodiscard]] u32 mf_evr_dll_get_class_object(MfPlatManager& mgr, Marshaler& m, GuestAddr rclsid, GuestAddr riid,
                                              GuestAddr ppv);

}  // namespace vitreo::winapi::evr
