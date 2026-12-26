#pragma once
/// @file msi_automation.hpp
/// @brief msi.dll's automation interface (Learn "Automation Interface
/// Reference"): the Session, Installer, Database, View, Record, SummaryInfo,
/// FeatureInfo, RecordList, StringList and UIPreview objects a script custom
/// action uses, over the MSIHANDLE API (the same export handlers a DLL
/// custom action reaches; a remote handle relays to the engine).
///
/// Every DISPID, invoke kind and argument count is the one msi.dll's type
/// library declares (tools/oracle_probe/msi_automation/msi_typelib.expected,
/// generated into msi_automation_members.inc). A failing API call is
/// DISP_E_EXCEPTION with scode E_FAIL, source "Msi API Error" and the
/// description "<Member>,<Parameter names>" (measured:
/// tools/oracle_probe/msi_script, a deferred Session.Property put is
/// "Property,Name").

#include <vitreo/common.hpp>
#include "winapi/script/vbscript/vbs_value.hpp"

#include <memory>

namespace vitreo::winapi::inline msi {

class MsiManager;
class CustomActionProcess;

/// The calls the automation objects make (msi_automation.cpp).
class AutomationApi;

/// An API caller for this process: handlers of @p mgr, argument staging in
/// @p host's scratch memory.
[[nodiscard]] std::shared_ptr<AutomationApi> make_automation_api(MsiManager& mgr, CustomActionProcess& host);

/// The Session object for install handle @p hinstall (not closed by the
/// object: the caller owns it).
[[nodiscard]] vbscript::ObjectRef make_session_object(std::shared_ptr<AutomationApi> api, u32 hinstall);
/// The Installer object (WindowsInstaller.Installer).
[[nodiscard]] vbscript::ObjectRef make_installer_object(std::shared_ptr<AutomationApi> api);

}  // namespace vitreo::winapi::msi
