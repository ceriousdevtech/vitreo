// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file mf_inproc_classes.hpp
/// @brief The Media Foundation in-process COM servers: which DLL
/// serves which CLSID, the HKCR\CLSID\{clsid}\InprocServer32 keys Windows
/// registers for them, and each DLL's DllGetClassObject. Every row is
/// recorded: tests/oracle_data/mf_m7_probe{64,32}.expected "== M7 inproc
/// servers" (registry value type, directory, file, ThreadingModel; which DLL
/// answers which CLSID) and mf_m6_session_probe "cf ... InprocServer32" for
/// the two extra evr.dll classes.

#include "winapi/core/thunk_registry.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <string_view>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline media {

struct MfInprocClass {
    MfGuid clsid;
    const char* dll;
    /// REG_EXPAND_SZ "%SystemRoot%\System32\<dll>" in both registry views
    /// (recorded type=2 for mfreadwrite, msvproc and the evr pipeline
    /// optimizer); otherwise REG_SZ "C:\Windows\System32\<dll>" (64-bit
    /// view) / "C:\Windows\SysWOW64\<dll>" (32-bit view).
    bool expand_sz;
};

/// Every served class (recorded ThreadingModel: "Both" for each).
[[nodiscard]] const std::vector<MfInprocClass>& mf_inproc_classes();

struct MfServerDll {
    const char* dll;
    /// Recorded "exports ... DllRegisterServer=1".
    bool self_registering;
};

/// The server DLLs M7 adds as built-in modules (evr.dll and mfreadwrite.dll
/// already are; mf.dll serves none of these classes).
[[nodiscard]] const std::vector<MfServerDll>& mf_server_dlls();

/// DllGetClassObject(REFCLSID, REFIID, LPVOID*) of @p dll: an IClassFactory
/// (or the interface asked for) when @p dll's rows name the CLSID;
/// CLASS_E_CLASSNOTAVAILABLE with *ppv NULL for every other CLSID (recorded
/// "DllGetClassObject(<other>) -> 80040111 out=null").
[[nodiscard]] u32 mf_dll_get_class_object(MfPlatManager& mgr, std::string_view dll, Marshaler& m, GuestAddr rclsid,
                                          GuestAddr riid, GuestAddr ppv);

/// Writes every row's InprocServer32 default value and ThreadingModel in
/// both registry views (HKLM\SOFTWARE\Classes\CLSID). HRESULT.
[[nodiscard]] u32 seed_inbox_com_classes(MfRegistry& reg);

/// Removes what seed_inbox_com_classes wrote: a value is deleted only when
/// its data equals the seeded data, and a key left empty is deleted, so a
/// class an application registered itself survives. Idempotent. HRESULT.
[[nodiscard]] u32 unseed_inbox_com_classes(MfRegistry& reg);

/// The "{xxxxxxxx-...}" upper-case braced text of @p g.
[[nodiscard]] std::wstring mf_clsid_key_text(const MfGuid& g);

}  // namespace vitreo::winapi::media
