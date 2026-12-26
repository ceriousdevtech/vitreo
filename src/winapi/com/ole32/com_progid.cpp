// SPDX-License-Identifier: LGPL-2.1-only

/// @file com_progid.cpp
/// @brief ProgID <-> CLSID lookup: ProgIDFromCLSID and CLSIDFromProgID.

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

void ComCoreManager::impl_ProgIDFromCLSID(Marshaler& m) {
    constexpr u32 REGDB_E_READREGDB = 0x80040150u;
    constexpr u32 REGDB_E_CLASSNOTREG = 0x80040154u;
    const GuestAddr clsid_ptr = m.arg_ptr(0);
    const GuestAddr out_ptr = m.arg_ptr(1);
    if (clsid_ptr == 0 || out_ptr == 0) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    (void)m.write_ptr(out_ptr, 0);
    if (m_registry == nullptr) {
        m.set_return(REGDB_E_READREGDB);
        return;
    }
    auto clsid = m.read_struct<Guid>(clsid_ptr);
    if (clsid.is_err()) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    const std::string guid = format_guid(clsid.value());
    const std::wstring key_path = L"CLSID\\" +
        std::wstring(guid.begin(), guid.end()) + L"\\ProgID";
    auto key = m_registry->open_key(
        capsule::HKEY_CLASSES_ROOT, key_path, false);
    if (key.is_err()) {
        m.set_return(REGDB_E_CLASSNOTREG);
        return;
    }
    auto value = m_registry->query_value(key.value(), L"");
    m_registry->close_key(key.value());
    if (value.is_err()) {
        m.set_return(REGDB_E_CLASSNOTREG);
        return;
    }
    if (value.value().type != capsule::RegType::Sz ||
        !std::holds_alternative<std::wstring>(value.value().data)) {
        m.set_return(REGDB_E_READREGDB);
        return;
    }
    const std::wstring& wide_progid =
        std::get<std::wstring>(value.value().data);
    const std::string progid(wide_progid.begin(), wide_progid.end());
    const GuestAddr buffer = co_task_mem_alloc_guest(
        (progid.size() + 1) * sizeof(u16));
    if (buffer == 0) {
        m.set_return(0x8007000Eu);
        return;
    }
    if (m.write_wide_string(buffer, progid).is_err() ||
        m.write_ptr(out_ptr, buffer).is_err()) {
        co_task_mem_free_guest(buffer);
        m.set_return(REGDB_E_READREGDB);
        return;
    }
    m.set_return(com::S_OK);
}

u32 ComCoreManager::clsid_from_progid_text(const std::u16string& progid, Guid& clsid) {
    if (m_registry == nullptr || progid.empty()) return com::CO_E_CLASSSTRING;
    const std::wstring key_path(progid.begin(), progid.end());
    auto key = m_registry->open_key(
        capsule::HKEY_CLASSES_ROOT, key_path + L"\\CLSID", false);
    if (key.is_err()) return com::CO_E_CLASSSTRING;
    auto value = m_registry->query_value(key.value(), L"");
    m_registry->close_key(key.value());
    if (value.is_err() || value.value().type != capsule::RegType::Sz ||
        !std::holds_alternative<std::wstring>(value.value().data)) {
        return com::CO_E_CLASSSTRING;
    }
    const std::wstring& wide_clsid = std::get<std::wstring>(value.value().data);
    const std::string clsid_text(wide_clsid.begin(), wide_clsid.end());
    return parse_guid_string(clsid_text, clsid) ? com::S_OK : com::CO_E_CLASSSTRING;
}

void ComCoreManager::impl_CLSIDFromProgID(Marshaler& m) {
    const GuestAddr progid_ptr = m.arg_ptr(0);
    const GuestAddr clsid_ptr = m.arg_ptr(1);
    if (progid_ptr == 0 || clsid_ptr == 0) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    if (m_registry == nullptr) {
        m.set_return(com::CO_E_CLASSSTRING);
        return;
    }
    auto progid = m.read_wide_string(progid_ptr);
    if (progid.is_err() || progid.value().empty()) {
        m.set_return(com::CO_E_CLASSSTRING);
        return;
    }
    const std::wstring key_path(
        progid.value().begin(), progid.value().end());
    auto key = m_registry->open_key(
        capsule::HKEY_CLASSES_ROOT, key_path + L"\\CLSID", false);
    if (key.is_err()) {
        m.set_return(com::CO_E_CLASSSTRING);
        return;
    }
    auto value = m_registry->query_value(key.value(), L"");
    m_registry->close_key(key.value());
    if (value.is_err() || value.value().type != capsule::RegType::Sz ||
        !std::holds_alternative<std::wstring>(value.value().data)) {
        m.set_return(com::CO_E_CLASSSTRING);
        return;
    }
    const std::wstring& wide_clsid =
        std::get<std::wstring>(value.value().data);
    const std::string clsid_text(wide_clsid.begin(), wide_clsid.end());
    Guid clsid{};
    if (!parse_guid_string(clsid_text, clsid)) {
        m.set_return(com::CO_E_CLASSSTRING);
        return;
    }
    const auto result = m.write_struct<Guid>(clsid_ptr, clsid);
    m.set_return(result.is_ok() ? com::S_OK : com::E_INVALIDARG);
}

} // namespace vitreo::winapi::ole32
