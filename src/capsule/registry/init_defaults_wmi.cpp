// SPDX-License-Identifier: LGPL-2.1-only

/// @file init_defaults_wmi.cpp
/// @brief Capsule registry: the in-box WMI client classes (REG-001).
///
/// The classes of wbemprox.dll, wmiutils.dll and fastprox.dll that
/// applications create through CoCreateInstance / CoGetClassObject (the
/// .NET System.Management classes among them), registered as Windows 11
/// registers them in both registry views (`reg query` on winoracle):
/// description, InprocServer32 REG_EXPAND_SZ
/// %systemroot%\system32\wbem\<dll> with ThreadingModel Both, and WbemContext's
/// Implemented Categories key. Vitreo serves those DLLs itself
/// (winapi/com/ole32/wmi_utilities.hpp).

#include "capsule/registry/registry.hpp"

#include <string>

namespace vitreo::capsule {

void Registry::seed_wmi_classes() {
    using namespace std::string_literals;
    struct WmiClass {
        const wchar_t* clsid;
        const wchar_t* description;
        const wchar_t* dll;
    };
    static constexpr WmiClass kClasses[] = {
        {L"{4590F811-1D3A-11D0-891F-00AA004B2E24}", L"WBEM Locator", L"wbemprox.dll"},
        {L"{CB8555CC-9128-11D1-AD9B-00C04FD8FDFF}", L"WbemAdministrativeLocator Class", L"wbemprox.dll"},
        {L"{CD184336-9128-11D1-AD9B-00C04FD8FDFF}", L"WbemAuthenticatedLocator Class", L"wbemprox.dll"},
        {L"{443E7B79-DE31-11D2-B340-00104BCC4B4A}", L"WbemUnauthenticatedLocator Class", L"wbemprox.dll"},
        {L"{CF4CC405-E2C5-4DDD-B3CE-5E7582D8C9FA}", L"WbemDefaultPathParser", L"wmiutils.dll"},
        {L"{EB87E1BD-3233-11D2-AEC9-00C04FB68820}", L"WbemStatusCode", L"wmiutils.dll"},
        {L"{674B6698-EE92-11D0-AD71-00C04FD8FDFF}", L"Microsoft WBEM Call Context", L"fastprox.dll"},
        {L"{9A653086-174F-11D2-B5F9-00104B703EFD}", L"Microsoft WBEM WBEM Class Object", L"fastprox.dll"},
        {L"{8D1C559D-84F0-4BB3-A7D5-56A7435A9BA6}", L"Microsoft WBEM WMI Object Factory", L"fastprox.dll"},
    };
    for (const wchar_t* view : {L"SOFTWARE\\Classes\\CLSID\\", L"SOFTWARE\\Classes\\WOW6432Node\\CLSID\\"}) {
        for (const WmiClass& c : kClasses) {
            const std::wstring root = std::wstring(view) + c.clsid;
            if (RegNode* node = walk_path(m_hklm.get(), split_reg_path(root), /*create=*/true)) {
                node->values[L""] = RegValue{RegType::Sz, {std::wstring(c.description)}};
            }
            if (RegNode* inproc = walk_path(m_hklm.get(), split_reg_path(root + L"\\InprocServer32"),
                                            /*create=*/true)) {
                inproc->values[L""] =
                    RegValue{RegType::ExpandSz, {L"%systemroot%\\system32\\wbem\\"s + c.dll}};
                inproc->values[L"ThreadingModel"] = RegValue{RegType::Sz, {L"Both"s}};
            }
        }
        // WbemContext: CATID {00000003-...}, as Windows lists it.
        (void)walk_path(m_hklm.get(),
                        split_reg_path(std::wstring(view) +
                                       L"{674B6698-EE92-11D0-AD71-00C04FD8FDFF}\\Implemented Categories\\"
                                       L"{00000003-0000-0000-C000-000000000046}"),
                        /*create=*/true);
    }
}

} // namespace vitreo::capsule
