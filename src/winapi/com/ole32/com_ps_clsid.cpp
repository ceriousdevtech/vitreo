// SPDX-License-Identifier: LGPL-2.1-only

/// @file com_ps_clsid.cpp
/// @brief Proxy/stub CLSID registration: CoRegisterPSClsid and CoGetPSClsid.

#include "com_core.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "filter_graph.hpp"
#include "ole_guid_internal.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "winapi/com/rpcrt4/rpcrt4.hpp"
#include "capsule/registry/registry.hpp"
#include "capsule/vfs/vfs.hpp"
#include "ipc/ipc_gate.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ole32 {

void ComCoreManager::impl_CoRegisterPSClsid(Marshaler& m) {
    const GuestAddr iid_ptr = m.arg_ptr(0);
    const GuestAddr clsid_ptr = m.arg_ptr(1);
    if (iid_ptr == 0 || clsid_ptr == 0) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    auto iid = m.read_struct<Guid>(iid_ptr);
    auto clsid = m.read_struct<Guid>(clsid_ptr);
    if (iid.is_err() || clsid.is_err()) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    std::lock_guard lock(m_proxy_stub_mutex);
    m_proxy_stub_clsids[format_guid(iid.value())] = clsid.value();
    m.set_return(com::S_OK);
}

void ComCoreManager::impl_CoGetPSClsid(Marshaler& m) {
    constexpr u32 REGDB_E_IIDNOTREG = 0x80040155u;
    const GuestAddr iid_ptr = m.arg_ptr(0);
    const GuestAddr clsid_ptr = m.arg_ptr(1);
    if (iid_ptr == 0 || clsid_ptr == 0) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    auto iid = m.read_struct<Guid>(iid_ptr);
    if (iid.is_err()) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    const std::string iid_text = format_guid(iid.value());
    {
        std::lock_guard lock(m_proxy_stub_mutex);
        auto registered = m_proxy_stub_clsids.find(iid_text);
        if (registered != m_proxy_stub_clsids.end()) {
            const auto result = m.write_struct<Guid>(
                clsid_ptr, registered->second);
            m.set_return(result.is_ok() ? com::S_OK : com::E_INVALIDARG);
            return;
        }
    }

    if (m_registry == nullptr) {
        m.set_return(REGDB_E_IIDNOTREG);
        return;
    }
    const std::wstring key_path = L"Interface\\" +
        std::wstring(iid_text.begin(), iid_text.end()) +
        L"\\ProxyStubClsid32";
    auto key = m_registry->open_key(
        capsule::HKEY_CLASSES_ROOT, key_path, false);
    if (key.is_err()) {
        m.set_return(REGDB_E_IIDNOTREG);
        return;
    }
    auto value = m_registry->query_value(key.value(), L"");
    m_registry->close_key(key.value());
    if (value.is_err() || value.value().type != capsule::RegType::Sz ||
        !std::holds_alternative<std::wstring>(value.value().data)) {
        m.set_return(REGDB_E_IIDNOTREG);
        return;
    }
    const std::wstring& wide_clsid =
        std::get<std::wstring>(value.value().data);
    const std::string clsid_text(wide_clsid.begin(), wide_clsid.end());
    Guid clsid{};
    if (!parse_guid_string(clsid_text, clsid)) {
        m.set_return(REGDB_E_IIDNOTREG);
        return;
    }
    const auto result = m.write_struct<Guid>(clsid_ptr, clsid);
    m.set_return(result.is_ok() ? com::S_OK : com::E_INVALIDARG);
}

} // namespace vitreo::winapi::ole32
