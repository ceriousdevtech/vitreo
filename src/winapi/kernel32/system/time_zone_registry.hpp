// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file time_zone_registry.hpp
/// @brief The time-zone database as the registry shows it.
///
/// HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Time Zones\<key>
/// (Display, Std, Dlt, TZI = REG_TZI_FORMAT, "Dynamic DST" per-year TZIs,
/// TzVersion on the parent) and HKLM\SYSTEM\CurrentControlSet\Control\
/// TimeZoneInformation (the current zone, TimeZoneKeyName). Layout measured
/// on Windows 11 (tools/oracle_probe/tz_registry_probe.c); content generated
/// from CLDR windowsZones and the IANA database through the host ICU, never
/// copied from Windows. MUI_Display / MUI_Std / MUI_Dlt (tzres.dll string
/// references) are not published: Vitreo has no tzres.dll strings, and
/// readers fall back to Display / Std / Dlt.

#include "capsule/registry/registry.hpp"

#include <string>

namespace vitreo::winapi::inline kernel32 {

/// Rebuild Time Zones when the IANA release changed, and rewrite
/// TimeZoneInformation for the current zone. Called at every process start.
void publish_time_zone_registry(capsule::Registry& registry);

/// Delete @p name under @p parent with all its subkeys.
void delete_registry_tree(capsule::Registry& registry, capsule::RegHandle parent, const std::wstring& name);

} // namespace vitreo::winapi::kernel32
