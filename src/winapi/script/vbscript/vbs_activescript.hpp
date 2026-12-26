#pragma once
/// @file vbs_activescript.hpp
/// @brief vbscript.dll's Active Scripting COM surface: the VBScript engine
/// object (CLSID_VBScript) a guest host creates, with IActiveScript,
/// IActiveScriptParse32/64, IActiveScriptParseProcedure(Old/2)32/64,
/// IActiveScriptProperty and IObjectSafety, and the IActiveScriptError
/// object it reports errors with.
///
/// Contract: activscp.h (SDK 10.0.26100: vtable orders, SCRIPTSTATE_*,
/// SCRIPTTEXT_*, SCRIPTITEM_*, SCRIPTINFO_*, SCRIPT_E_REPORTED) and Learn
/// "Active Script Interfaces"; objsafe.h (IObjectSafety, INTERFACESAFE_*).
/// Positions an IActiveScriptError reports are zero-based (lines from the
/// block's ulStartingLineNumber).

#include "winapi/script/vbscript/vbs_com.hpp"

namespace vitreo::winapi::vbscript {

/// CLSID_VBScript {B54F3741-5B07-11cf-A4B0-00AA004A55E8} (HKCR, measured).
inline constexpr Guid kClsidVBScript{0xB54F3741, 0x5B07, 0x11CF, {0xA4, 0xB0, 0x00, 0xAA, 0x00, 0x4A, 0x55, 0xE8}};

/// A new engine object as an AddRef'd guest IUnknown, or 0.
[[nodiscard]] GuestAddr create_active_script(GuestComPort& port);
/// IClassFactory for CLSID_VBScript (vbscript.dll's DllGetClassObject).
[[nodiscard]] GuestAddr active_script_class_factory(GuestComPort& port);
/// The vtable thunks of the engine object (vbscript.dll exports).
[[nodiscard]] const std::vector<ThunkExport>& active_script_thunk_exports();

}  // namespace vitreo::winapi::vbscript
