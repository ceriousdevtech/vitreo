// SPDX-License-Identifier: LGPL-2.1-only

/// @file com_running_object_table.cpp
/// @brief The running object table: GetRunningObjectTable and its
/// IRunningObjectTable methods, with moniker equality for lookups.

#include "com_core.hpp"
#include "filter_graph.hpp"
#include "ole_guid_internal.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "winapi/com/rpcrt4/rpcrt4.hpp"
#include "winapi/common/elevation.hpp"
#include "capsule/registry/registry.hpp"
#include "capsule/vfs/vfs.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <limits>
#include <string>
#include <unistd.h>
#include <vector>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::winapi::inline ole32 {

bool ComCoreManager::monikers_equal(
    Marshaler& m, GuestAddr left, GuestAddr right) {
    if (left == right) return true;
    if (left == 0 || right == 0 || !m_guest_call) return false;
    const usize pointer_size = m.cpu_is_64bit() ? 8u : 4u;
    const auto vtable = m.read_ptr(left);
    if (!vtable.is_ok() || vtable.value() == 0) return false;
    const auto is_equal = m.read_ptr(
        static_cast<GuestAddr>(vtable.value()) + 13 * pointer_size);
    if (!is_equal.is_ok() || is_equal.value() == 0) return false;
    const u64 args[2] = {left, right};
    return static_cast<u32>(m_guest_call(
        static_cast<GuestAddr>(is_equal.value()), args, 2,
        m.cpu_is_64bit())) == com::S_OK;
}

void ComCoreManager::impl_GetRunningObjectTable(Marshaler& m) {
    using hresult::E_UNEXPECTED;
    const u32 reserved = static_cast<u32>(m.arg(0));
    const GuestAddr out_ptr = m.arg_ptr(1);
    if (reserved != 0) {
        m.set_return(E_UNEXPECTED);
        return;
    }
    if (out_ptr == 0 || m_thunks == nullptr) {
        m.set_return(com::E_INVALIDARG);
        return;
    }

    std::lock_guard lock(m_running_object_table_mutex);
    if (m_running_object_table == 0) {
        static constexpr std::array<std::string_view, 10> methods{{
            "Vitreo_ROT_QueryInterface", "Vitreo_ROT_AddRef",
            "Vitreo_ROT_Release", "Vitreo_ROT_Register",
            "Vitreo_ROT_Revoke", "Vitreo_ROT_IsRunning",
            "Vitreo_ROT_GetObject", "Vitreo_ROT_NoteChangeTime",
            "Vitreo_ROT_GetTimeOfLastChange", "Vitreo_ROT_EnumRunning"}};
        const usize pointer_size = m.cpu_is_64bit() ? 8u : 4u;
        const GuestAddr object = co_task_mem_alloc_guest(
            pointer_size * (methods.size() + 1));
        if (object == 0) {
            m.set_return(0x8007000Eu);
            return;
        }
        const GuestAddr vtable = object + pointer_size;
        if (m.write_ptr(object, vtable).is_err()) {
            m.set_return(com::E_INVALIDARG);
            return;
        }
        for (usize i = 0; i < methods.size(); ++i) {
            auto thunk = m_thunks->get_thunk_address("ole32.dll", methods[i]);
            if (thunk.is_err() ||
                m.write_ptr(vtable + i * pointer_size, thunk.value()).is_err()) {
                m.set_return(com::E_INVALIDARG);
                return;
            }
        }
        m_running_object_table = object;
    }
    ++m_running_object_table_refs;
    if (m.write_ptr(out_ptr, m_running_object_table).is_err()) {
        --m_running_object_table_refs;
        m.set_return(com::E_INVALIDARG);
        return;
    }
    m.set_return(com::S_OK);
}

void ComCoreManager::running_object_table_query_interface(Marshaler& m) {
    constexpr Guid IID_IROT{0x00000010u, 0, 0,
        {0xC0,0,0,0,0,0,0,0x46}};
    const GuestAddr iid_ptr = m.arg_ptr(1);
    const GuestAddr out_ptr = m.arg_ptr(2);
    auto iid = m.read_struct<Guid>(iid_ptr);
    if (m.arg_ptr(0) != m_running_object_table || iid.is_err() || out_ptr == 0) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    if (!guid_equal(iid.value(), IID_IUNKNOWN) &&
        !guid_equal(iid.value(), IID_IROT)) {
        (void)m.write_ptr(out_ptr, 0);
        m.set_return(0x80004002u);
        return;
    }
    std::lock_guard lock(m_running_object_table_mutex);
    ++m_running_object_table_refs;
    (void)m.write_ptr(out_ptr, m_running_object_table);
    m.set_return(com::S_OK);
}

void ComCoreManager::running_object_table_add_ref(Marshaler& m) {
    std::lock_guard lock(m_running_object_table_mutex);
    m.set_return(++m_running_object_table_refs);
}

void ComCoreManager::running_object_table_release(Marshaler& m) {
    std::lock_guard lock(m_running_object_table_mutex);
    if (m_running_object_table_refs > 1) --m_running_object_table_refs;
    m.set_return(m_running_object_table_refs);
}

void ComCoreManager::running_object_table_register(Marshaler& m) {
    const GuestAddr object = m.arg_ptr(2);
    const GuestAddr moniker = m.arg_ptr(3);
    const GuestAddr cookie_out = m.arg_ptr(4);
    if (object == 0 || moniker == 0 || cookie_out == 0 || !m_guest_call) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    (void)guest_iunknown_addref(m, object);
    (void)guest_iunknown_addref(m, moniker);
    std::string display_name;
    {
        std::lock_guard moniker_lock(m_item_monikers_mutex);
        const auto item = m_item_monikers.find(moniker);
        if (item != m_item_monikers.end()) {
            display_name = item->second.delimiter + item->second.item;
        }
    }
    // Learn IRunningObjectTable::Register: a moniker already in the table
    // is registered again and reported with MK_S_MONIKERALREADYREGISTERED
    // (measured through RegisterActiveObject, ole_active_object_probe).
    bool duplicate = false;
    {
        std::vector<GuestAddr> registered;
        {
            std::lock_guard lock(m_running_object_table_mutex);
            for (const auto& entry : m_running_objects) registered.push_back(entry.moniker);
        }
        for (const GuestAddr other : registered) {
            if (monikers_equal(m, other, moniker)) {
                duplicate = true;
                break;
            }
        }
    }
    u32 cookie = 0;
    {
        std::lock_guard lock(m_running_object_table_mutex);
        cookie = m_next_running_object_cookie++;
    }
    std::shared_ptr<ipc::RotObjectRegistration> shared_registration;
    if (!m_capsule_root.empty() && !display_name.empty()) {
        shared_registration = std::make_shared<ipc::RotObjectRegistration>(
            m_capsule_root, display_name, cookie, object,
            m.cpu_is_64bit() ? 8u : 4u);
    }
    {
        std::lock_guard lock(m_running_object_table_mutex);
        m_running_objects.push_back(RunningObjectEntry{
            cookie, object, moniker, {}, std::move(shared_registration)});
    }
    (void)m.write_u32(cookie_out, cookie);
    ipc::ipc_log(
        "ROT Register cookie=%u object=0x%llx moniker='%s' shared=%d",
        cookie, static_cast<unsigned long long>(object), display_name.c_str(),
        !display_name.empty() ? 1 : 0);
    m.set_return(duplicate ? 0x000401E7u /* MK_S_MONIKERALREADYREGISTERED */ : com::S_OK);
}

void ComCoreManager::running_object_table_revoke(Marshaler& m) {
    const u32 cookie = static_cast<u32>(m.arg(1));
    RunningObjectEntry removed{};
    {
        std::lock_guard lock(m_running_object_table_mutex);
        auto it = std::find_if(m_running_objects.begin(), m_running_objects.end(),
            [cookie](const auto& entry) { return entry.cookie == cookie; });
        if (it == m_running_objects.end()) {
            m.set_return(0x800401E3u);
            return;
        }
        removed = *it;
        m_running_objects.erase(it);
    }
    guest_iunknown_release(m, removed.object);
    guest_iunknown_release(m, removed.moniker);
    m.set_return(com::S_OK);
}

void ComCoreManager::running_object_table_is_running(Marshaler& m) {
    const GuestAddr moniker = m.arg_ptr(1);
    std::vector<GuestAddr> monikers;
    {
        std::lock_guard lock(m_running_object_table_mutex);
        for (const auto& entry : m_running_objects) monikers.push_back(entry.moniker);
    }
    const bool found = std::any_of(monikers.begin(), monikers.end(),
        [&](GuestAddr candidate) { return monikers_equal(m, candidate, moniker); });
    m.set_return(found ? com::S_OK : com::S_FALSE);
}

void ComCoreManager::running_object_table_get_object(Marshaler& m) {
    const GuestAddr moniker = m.arg_ptr(1);
    const GuestAddr out_ptr = m.arg_ptr(2);
    if (moniker == 0 || out_ptr == 0) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    (void)m.write_ptr(out_ptr, 0);
    std::string display_name;
    {
        std::lock_guard moniker_lock(m_item_monikers_mutex);
        const auto item = m_item_monikers.find(moniker);
        if (item != m_item_monikers.end()) {
            display_name = item->second.delimiter + item->second.item;
        }
    }
    ipc::ipc_log("ROT GetObject moniker='%s'", display_name.c_str());
    std::vector<RunningObjectEntry> entries;
    {
        std::lock_guard lock(m_running_object_table_mutex);
        entries = m_running_objects;
    }
    for (const auto& entry : entries) {
        if (!monikers_equal(m, entry.moniker, moniker)) continue;
        (void)guest_iunknown_addref(m, entry.object);
        (void)m.write_ptr(out_ptr, entry.object);
        m.set_return(com::S_OK);
        return;
    }

    ipc::RotObjectSnapshot remote{};
    if (!display_name.empty() &&
        ipc::find_rot_object(m_capsule_root, display_name, remote) &&
        remote.owner_pid != static_cast<u32>(::getpid()) &&
        ipc::remote_process_endpoint_available(
            static_cast<pid_t>(remote.owner_pid))) {
        GuestAddr vtable = 0;
        auto vtable_bytes = std::span<Byte>(
            reinterpret_cast<Byte*>(&vtable), remote.pointer_size);
        if (ipc::remote_read_process_memory(
                static_cast<pid_t>(remote.owner_pid), remote.object,
                vtable_bytes) &&
            vtable != 0) {
            if (remote.pointer_size == 4) vtable &= 0xFFFFFFFFu;
            GuestAddr add_ref = 0;
            auto add_ref_bytes = std::span<Byte>(
                reinterpret_cast<Byte*>(&add_ref), remote.pointer_size);
            if (ipc::remote_read_process_memory(
                    static_cast<pid_t>(remote.owner_pid),
                    vtable + remote.pointer_size, add_ref_bytes) &&
                add_ref != 0) {
                if (remote.pointer_size == 4) add_ref &= 0xFFFFFFFFu;
                const std::array<u64, 1> args{remote.object};
                const auto add_ref_result = ipc::remote_call_guest(
                    static_cast<pid_t>(remote.owner_pid), add_ref, args,
                    m_elevation != nullptr && m_elevation->is_elevated());
                if (add_ref_result) {
                    ipc::ComClassSnapshot owner{
                        remote.owner_pid, remote.cookie, remote.object, 0, 0,
                        remote.pointer_size};
                    const GuestAddr proxy = create_remote_iunknown_proxy(
                        m, owner, remote.object, IID_IUNKNOWN);
                    if (proxy != 0 && m.write_ptr(out_ptr, proxy).is_ok()) {
                        ipc::ipc_log(
                            "ROT GetObject remote owner=%u object=0x%llx "
                            "proxy=0x%llx",
                            remote.owner_pid,
                            static_cast<unsigned long long>(remote.object),
                            static_cast<unsigned long long>(proxy));
                        m.set_return(com::S_OK);
                        return;
                    }
                }
            }
        }
    }
    m.set_return(0x800401E3u);
}

void ComCoreManager::running_object_table_note_change_time(Marshaler& m) {
    const u32 cookie = static_cast<u32>(m.arg(1));
    const GuestAddr time_ptr = m.arg_ptr(2);
    std::array<u8, 8> value{};
    if (time_ptr == 0 || m.memory().read_bytes(time_ptr, value.data(), 8).is_err()) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    std::lock_guard lock(m_running_object_table_mutex);
    auto it = std::find_if(m_running_objects.begin(), m_running_objects.end(),
        [cookie](const auto& entry) { return entry.cookie == cookie; });
    if (it == m_running_objects.end()) {
        m.set_return(0x800401E3u);
        return;
    }
    it->last_change = value;
    m.set_return(com::S_OK);
}

void ComCoreManager::running_object_table_get_time_of_last_change(Marshaler& m) {
    const GuestAddr moniker = m.arg_ptr(1);
    const GuestAddr time_ptr = m.arg_ptr(2);
    std::vector<RunningObjectEntry> entries;
    {
        std::lock_guard lock(m_running_object_table_mutex);
        entries = m_running_objects;
    }
    for (const auto& entry : entries) {
        if (!monikers_equal(m, entry.moniker, moniker)) continue;
        const auto result = m.memory().write_bytes(
            time_ptr, entry.last_change.data(), entry.last_change.size());
        m.set_return(result.is_ok() ? com::S_OK : com::E_INVALIDARG);
        return;
    }
    m.set_return(0x800401E3u);
}

void ComCoreManager::running_object_table_enum_running(Marshaler& m) {
    const GuestAddr out_ptr = m.arg_ptr(1);
    if (out_ptr != 0) (void)m.write_ptr(out_ptr, 0);
    m.set_return(0x80004001u);
}

} // namespace vitreo::winapi::ole32
