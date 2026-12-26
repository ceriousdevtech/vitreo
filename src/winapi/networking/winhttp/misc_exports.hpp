// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file misc_exports.hpp
/// @brief winhttp.dll exports implemented outside WinHttpManager
///        (misc_exports.cpp).

#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline winhttp {

void winhttp_DllCanUnloadNow(Marshaler& m);
void winhttp_DllGetClassObject(Marshaler& m);
void winhttp_Private1(Marshaler& m);
void winhttp_SvchostPushServiceGlobals(Marshaler& m);
void winhttp_WinHttpAddRequestHeadersEx(Marshaler& m);
void winhttp_WinHttpAutoProxySvcMain(Marshaler& m);
void winhttp_WinHttpCheckPlatform(Marshaler& m);
void winhttp_WinHttpConnectionDeletePolicyEntries(Marshaler& m);
void winhttp_WinHttpConnectionDeletePolicyEntriesByAppSid(Marshaler& m);
void winhttp_WinHttpConnectionDeleteProxyInfo(Marshaler& m);
void winhttp_WinHttpConnectionFreeNameList(Marshaler& m);
void winhttp_WinHttpConnectionFreeProxyInfo(Marshaler& m);
void winhttp_WinHttpConnectionFreeProxyList(Marshaler& m);
void winhttp_WinHttpConnectionGetNameList(Marshaler& m);
void winhttp_WinHttpConnectionGetProxyInfo(Marshaler& m);
void winhttp_WinHttpConnectionGetProxyList(Marshaler& m);
void winhttp_WinHttpConnectionOnlyConvert(Marshaler& m);
void winhttp_WinHttpConnectionOnlyReceive(Marshaler& m);
void winhttp_WinHttpConnectionOnlySend(Marshaler& m);
void winhttp_WinHttpConnectionSetPolicyEntries(Marshaler& m);
void winhttp_WinHttpConnectionSetProxyInfo(Marshaler& m);
void winhttp_WinHttpConnectionUpdateIfIndexTable(Marshaler& m);
void winhttp_WinHttpCreateProxyList(Marshaler& m);
void winhttp_WinHttpCreateProxyManager(Marshaler& m);
void winhttp_WinHttpCreateProxyResult(Marshaler& m);
void winhttp_WinHttpCreateUiCompatibleProxyString(Marshaler& m);
void winhttp_WinHttpFreeProxySettingsEx(Marshaler& m);
void winhttp_WinHttpFreeQueryConnectionGroupResult(Marshaler& m);
void winhttp_WinHttpGetProxyForUrlHvsi(Marshaler& m);
void winhttp_WinHttpGetProxySettingsEx(Marshaler& m);
void winhttp_WinHttpGetProxySettingsResultEx(Marshaler& m);
void winhttp_WinHttpGetProxySettingsVersion(Marshaler& m);
void winhttp_WinHttpGetTunnelSocket(Marshaler& m);
void winhttp_WinHttpPacJsWorkerMain(Marshaler& m);
void winhttp_WinHttpProbeConnectivity(Marshaler& m);
void winhttp_WinHttpProtocolCompleteUpgrade(Marshaler& m);
void winhttp_WinHttpProtocolReceive(Marshaler& m);
void winhttp_WinHttpProtocolSend(Marshaler& m);
void winhttp_WinHttpQueryConnectionGroup(Marshaler& m);
void winhttp_WinHttpQueryHeadersEx(Marshaler& m);
void winhttp_WinHttpReadDataEx(Marshaler& m);
void winhttp_WinHttpReadProxySettings(Marshaler& m);
void winhttp_WinHttpReadProxySettingsHvsi(Marshaler& m);
void winhttp_WinHttpRefreshProxySettings(Marshaler& m);
void winhttp_WinHttpRegisterProxyChangeNotification(Marshaler& m);
void winhttp_WinHttpResetAutoProxy(Marshaler& m);
void winhttp_WinHttpResolverGetProxyForUrl(Marshaler& m);
void winhttp_WinHttpSaveProxyCredentials(Marshaler& m);
void winhttp_WinHttpSetDefaultProxyConfiguration(Marshaler& m);
void winhttp_WinHttpSetProxySettingsPerUser(Marshaler& m);
void winhttp_WinHttpSetSecureLegacyServersAppCompat(Marshaler& m);
void winhttp_WinHttpTimeFromSystemTime(Marshaler& m);
void winhttp_WinHttpTimeToSystemTime(Marshaler& m);
void winhttp_WinHttpUnregisterProxyChangeNotification(Marshaler& m);
void winhttp_WinHttpWriteProxySettings(Marshaler& m);

} // namespace vitreo::winapi::winhttp
