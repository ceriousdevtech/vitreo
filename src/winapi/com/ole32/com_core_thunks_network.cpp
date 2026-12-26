// SPDX-License-Identifier: LGPL-2.1-only
/// @file com_core_thunks_network.cpp
/// @brief ole32 thunks for INetworkListManager, INetworkConnection and INetwork.

#include "com_core.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "com_core_thunks_internal.hpp"

#include <atomic>
#include <cstdio>

namespace vitreo::winapi::inline ole32 {

// =============================================================================
// Export implementations
// =============================================================================

namespace {

void ole32_NetworkListManager_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_query_interface(m));
}

void ole32_NetworkListManager_AddRef(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_add_ref(m));
}

void ole32_NetworkListManager_Release(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_release(m));
}

void ole32_NetworkListManager_GetTypeInfoCount(Marshaler& m) {
    m.set_return(com::E_NOTIMPL);
}

void ole32_NetworkListManager_GetTypeInfo(Marshaler& m) {
    m.set_return(com::E_NOTIMPL);
}

void ole32_NetworkListManager_GetIDsOfNames(Marshaler& m) {
    m.set_return(com::E_NOTIMPL);
}

void ole32_NetworkListManager_Invoke(Marshaler& m) {
    m.set_return(com::E_NOTIMPL);
}

void ole32_NetworkListManager_GetNetworks(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_get_networks(m));
}

void ole32_NetworkListManager_GetNetwork(Marshaler& m) {
    m.set_return(com::E_NOTIMPL);
}

void ole32_NetworkListManager_GetNetworkConnections(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_get_network_connections(m));
}

void ole32_NetworkListManager_GetNetworkConnection(Marshaler& m) {
    m.set_return(com::E_NOTIMPL);
}

void ole32_NetworkListManager_get_IsConnectedToInternet(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_get_is_connected_to_internet(m));
}

void ole32_NetworkListManager_get_IsConnected(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_get_is_connected(m));
}

void ole32_NetworkListManager_GetConnectivity(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_get_connectivity(m));
}

void ole32_NetworkListManager_SetSimulatedProfileInfo(Marshaler& m) {
    m.set_return(com::E_NOTIMPL);
}

void ole32_NetworkListManager_ClearSimulatedProfileInfo(Marshaler& m) {
    m.set_return(com::E_NOTIMPL);
}

void ole32_NetworkListManager_Cpc_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_cpc_query_interface(m));
}

void ole32_NetworkListManager_Cpc_EnumConnectionPoints(Marshaler& m) {
    m.set_return(com::E_NOTIMPL);
}

void ole32_NetworkListManager_Cpc_FindConnectionPoint(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_cpc_find_connection_point(m));
}

void ole32_NetworkListManager_Cp_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_cp_query_interface(m));
}

void ole32_NetworkListManager_Cp_GetConnectionInterface(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) {
        m.set_return(com::E_POINTER);
        return;
    }
    Guid iid{0xDCB00001u, 0x570Fu, 0x4A9Bu,
             {0x8D, 0x69, 0x19, 0x9F, 0xDB, 0xA5, 0x72, 0x3B}};
    if (m.write_struct(out, iid).is_err()) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    m.set_return(com::S_OK);
}

void ole32_NetworkListManager_Cp_GetConnectionPointContainer(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_cp_get_container(m));
}

void ole32_NetworkListManager_Cp_Advise(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_cp_advise(m));
}

void ole32_NetworkListManager_Cp_Unadvise(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_cp_unadvise(m));
}

void ole32_NetworkListManager_Cp_EnumConnections(Marshaler& m) {
    m.set_return(com::E_NOTIMPL);
}

void ole32_NetworkListManager_Enum_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_enum_query_interface(m));
}

void ole32_NetworkListManager_Enum_AddRef(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_enum_add_ref(m));
}

void ole32_NetworkListManager_Enum_Release(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_enum_release(m));
}

void ole32_NetworkListManager_Enum_NewEnum(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) {
        m.set_return(com::E_POINTER);
        return;
    }
    (void)m.write_ptr(out, 0);
    m.set_return(com::E_NOTIMPL);
}

void ole32_NetworkListManager_Enum_Next(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_enum_next(m));
}

void ole32_NetworkListManager_Enum_Skip(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_enum_skip(m));
}

void ole32_NetworkListManager_Enum_Reset(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_enum_reset(m));
}

void ole32_NetworkListManager_Enum_Clone(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_list_manager_enum_clone(m));
}

void ole32_NetworkConnection_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_connection_query_interface(m));
}

void ole32_NetworkConnection_AddRef(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_connection_add_ref(m));
}

void ole32_NetworkConnection_Release(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_connection_release(m));
}

void ole32_NetworkConnection_GetNetwork(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_connection_get_network(m));
}

void ole32_NetworkConnection_get_IsConnectedToInternet(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_connection_get_is_connected_to_internet(m));
}

void ole32_NetworkConnection_get_IsConnected(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_connection_get_is_connected(m));
}

void ole32_NetworkConnection_GetConnectivity(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_connection_get_connectivity(m));
}

void ole32_NetworkConnection_GetConnectionId(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_connection_get_connection_id(m));
}

void ole32_NetworkConnection_GetAdapterId(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_connection_get_adapter_id(m));
}

void ole32_NetworkConnection_GetDomainType(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_connection_get_domain_type(m));
}

void ole32_Network_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_query_interface(m));
}

void ole32_Network_AddRef(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_add_ref(m));
}

void ole32_Network_Release(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_release(m));
}

void ole32_Network_GetNetworkId(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_get_network_id(m));
}

void ole32_Network_GetDomainType(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_get_domain_type(m));
}

void ole32_Network_get_IsConnectedToInternet(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_get_is_connected_to_internet(m));
}

void ole32_Network_get_IsConnected(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_get_is_connected(m));
}

void ole32_Network_GetConnectivity(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_get_connectivity(m));
}

void ole32_Network_GetCategory(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.network_get_category(m));
}

constexpr ExportRow<ComCoreManager> kNetworkListExports[] = {
    row<ComCoreManager, ole32_NetworkListManager_QueryInterface>(
        "Vitreo_NetworkListManager_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_NetworkListManager_AddRef>(
        "Vitreo_NetworkListManager_AddRef", 0, 4),
    row<ComCoreManager, ole32_NetworkListManager_Release>(
        "Vitreo_NetworkListManager_Release", 0, 4),
    row<ComCoreManager, ole32_NetworkListManager_GetTypeInfoCount>(
        "Vitreo_NetworkListManager_GetTypeInfoCount", 0, 8),
    row<ComCoreManager, ole32_NetworkListManager_GetTypeInfo>(
        "Vitreo_NetworkListManager_GetTypeInfo", 0, 16),
    row<ComCoreManager, ole32_NetworkListManager_GetIDsOfNames>(
        "Vitreo_NetworkListManager_GetIDsOfNames", 0, 24),
    row<ComCoreManager, ole32_NetworkListManager_Invoke>(
        "Vitreo_NetworkListManager_Invoke", 0, 36),
    row<ComCoreManager, ole32_NetworkListManager_GetNetworks>(
        "Vitreo_NetworkListManager_GetNetworks", 0, 12),
    row<ComCoreManager, ole32_NetworkListManager_GetNetwork>(
        "Vitreo_NetworkListManager_GetNetwork", 0, 24),
    row<ComCoreManager, ole32_NetworkListManager_GetNetworkConnections>(
        "Vitreo_NetworkListManager_GetNetworkConnections", 0, 8),
    row<ComCoreManager, ole32_NetworkListManager_GetNetworkConnection>(
        "Vitreo_NetworkListManager_GetNetworkConnection", 0, 24),
    row<ComCoreManager, ole32_NetworkListManager_get_IsConnectedToInternet>(
        "Vitreo_NetworkListManager_get_IsConnectedToInternet", 0, 8),
    row<ComCoreManager, ole32_NetworkListManager_get_IsConnected>(
        "Vitreo_NetworkListManager_get_IsConnected", 0, 8),
    row<ComCoreManager, ole32_NetworkListManager_GetConnectivity>(
        "Vitreo_NetworkListManager_GetConnectivity", 0, 8),
    row<ComCoreManager, ole32_NetworkListManager_SetSimulatedProfileInfo>(
        "Vitreo_NetworkListManager_SetSimulatedProfileInfo", 0, 8),
    row<ComCoreManager, ole32_NetworkListManager_ClearSimulatedProfileInfo>(
        "Vitreo_NetworkListManager_ClearSimulatedProfileInfo", 0, 4),
    row<ComCoreManager, ole32_NetworkListManager_Cpc_QueryInterface>(
        "Vitreo_NetworkListManager_Cpc_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_NetworkListManager_Cpc_EnumConnectionPoints>(
        "Vitreo_NetworkListManager_Cpc_EnumConnectionPoints", 0, 8),
    row<ComCoreManager, ole32_NetworkListManager_Cpc_FindConnectionPoint>(
        "Vitreo_NetworkListManager_Cpc_FindConnectionPoint", 0, 12),
    row<ComCoreManager, ole32_NetworkListManager_Cp_QueryInterface>(
        "Vitreo_NetworkListManager_Cp_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_NetworkListManager_Cp_GetConnectionInterface>(
        "Vitreo_NetworkListManager_Cp_GetConnectionInterface", 0, 8),
    row<ComCoreManager, ole32_NetworkListManager_Cp_GetConnectionPointContainer>(
        "Vitreo_NetworkListManager_Cp_GetConnectionPointContainer", 0, 8),
    row<ComCoreManager, ole32_NetworkListManager_Cp_Advise>(
        "Vitreo_NetworkListManager_Cp_Advise", 0, 12),
    row<ComCoreManager, ole32_NetworkListManager_Cp_Unadvise>(
        "Vitreo_NetworkListManager_Cp_Unadvise", 0, 8),
    row<ComCoreManager, ole32_NetworkListManager_Cp_EnumConnections>(
        "Vitreo_NetworkListManager_Cp_EnumConnections", 0, 8),
    row<ComCoreManager, ole32_NetworkListManager_Enum_QueryInterface>(
        "Vitreo_NetworkListManager_Enum_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_NetworkListManager_Enum_AddRef>(
        "Vitreo_NetworkListManager_Enum_AddRef", 0, 4),
    row<ComCoreManager, ole32_NetworkListManager_Enum_Release>(
        "Vitreo_NetworkListManager_Enum_Release", 0, 4),
    row<ComCoreManager, ole32_NetworkListManager_Enum_NewEnum>(
        "Vitreo_NetworkListManager_Enum_NewEnum", 0, 8),
    row<ComCoreManager, ole32_NetworkListManager_Enum_Next>(
        "Vitreo_NetworkListManager_Enum_Next", 0, 16),
    row<ComCoreManager, ole32_NetworkListManager_Enum_Skip>(
        "Vitreo_NetworkListManager_Enum_Skip", 0, 8),
    row<ComCoreManager, ole32_NetworkListManager_Enum_Reset>(
        "Vitreo_NetworkListManager_Enum_Reset", 0, 4),
    row<ComCoreManager, ole32_NetworkListManager_Enum_Clone>(
        "Vitreo_NetworkListManager_Enum_Clone", 0, 8),
    row<ComCoreManager, ole32_NetworkConnection_QueryInterface>(
        "Vitreo_NetworkConnection_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_NetworkConnection_AddRef>(
        "Vitreo_NetworkConnection_AddRef", 0, 4),
    row<ComCoreManager, ole32_NetworkConnection_Release>(
        "Vitreo_NetworkConnection_Release", 0, 4),
    row<ComCoreManager, ole32_NetworkConnection_GetNetwork>(
        "Vitreo_NetworkConnection_GetNetwork", 0, 8),
    row<ComCoreManager, ole32_NetworkConnection_get_IsConnectedToInternet>(
        "Vitreo_NetworkConnection_get_IsConnectedToInternet", 0, 8),
    row<ComCoreManager, ole32_NetworkConnection_get_IsConnected>(
        "Vitreo_NetworkConnection_get_IsConnected", 0, 8),
    row<ComCoreManager, ole32_NetworkConnection_GetConnectivity>(
        "Vitreo_NetworkConnection_GetConnectivity", 0, 8),
    row<ComCoreManager, ole32_NetworkConnection_GetConnectionId>(
        "Vitreo_NetworkConnection_GetConnectionId", 0, 8),
    row<ComCoreManager, ole32_NetworkConnection_GetAdapterId>(
        "Vitreo_NetworkConnection_GetAdapterId", 0, 8),
    row<ComCoreManager, ole32_NetworkConnection_GetDomainType>(
        "Vitreo_NetworkConnection_GetDomainType", 0, 8),
    row<ComCoreManager, ole32_Network_QueryInterface>(
        "Vitreo_Network_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Network_AddRef>(
        "Vitreo_Network_AddRef", 0, 4),
    row<ComCoreManager, ole32_Network_Release>(
        "Vitreo_Network_Release", 0, 4),
};

constexpr ExportRow<ComCoreManager> kNetworkIdExports[] = {
    row<ComCoreManager, ole32_Network_GetNetworkId>(
        "Vitreo_Network_GetNetworkId", 0, 8),
    row<ComCoreManager, ole32_Network_GetDomainType>(
        "Vitreo_Network_GetDomainType", 0, 8),
};

constexpr ExportRow<ComCoreManager> kNetworkStateExports[] = {
    row<ComCoreManager, ole32_Network_get_IsConnectedToInternet>(
        "Vitreo_Network_get_IsConnectedToInternet", 0, 8),
    row<ComCoreManager, ole32_Network_get_IsConnected>(
        "Vitreo_Network_get_IsConnected", 0, 8),
    row<ComCoreManager, ole32_Network_GetConnectivity>(
        "Vitreo_Network_GetConnectivity", 0, 8),
    row<ComCoreManager, ole32_Network_GetCategory>(
        "Vitreo_Network_GetCategory", 0, 8),
};

}  // namespace

/// INetworkListManager, INetworkConnection and INetwork vtable methods.
void append_com_network_thunks(DllExports& exports, ComCoreManager& mgr) {
    append_rows(exports, kNetworkListExports, mgr);
    auto nlm_unimplemented = [](const char* which, u16 bytes) {
        return ExportEntry{which, 0, [which](Marshaler& m) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ole32!%s\n", which);
            }
            m.set_return(com::E_NOTIMPL);
        }, bytes};
    };
    exports.entries.push_back(nlm_unimplemented("Vitreo_Network_GetName", 8));
    exports.entries.push_back(nlm_unimplemented("Vitreo_Network_SetName", 8));
    exports.entries.push_back(nlm_unimplemented("Vitreo_Network_GetDescription", 8));
    exports.entries.push_back(nlm_unimplemented("Vitreo_Network_SetDescription", 8));
    append_rows(exports, kNetworkIdExports, mgr);
    exports.entries.push_back(nlm_unimplemented("Vitreo_Network_GetNetworkConnections", 8));
    exports.entries.push_back(
        nlm_unimplemented("Vitreo_Network_GetTimeCreatedAndConnected", 20));
    append_rows(exports, kNetworkStateExports, mgr);
    exports.entries.push_back(nlm_unimplemented("Vitreo_Network_SetCategory", 8));
}

} // namespace vitreo::winapi::ole32
