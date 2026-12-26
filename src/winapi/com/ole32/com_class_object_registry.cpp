// SPDX-License-Identifier: LGPL-2.1-only

/// @file com_class_object_registry.cpp
/// @brief Class object registration: CoRegisterClassObject and CoRevokeClassObject.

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

void ComCoreManager::impl_CoRegisterClassObject(Marshaler& m) {
    const GuestAddr clsid_ptr = m.arg_ptr(0);
    const GuestAddr class_object = m.arg_ptr(1);
    const u32 context = static_cast<u32>(m.arg(2));
    const u32 flags = static_cast<u32>(m.arg(3));
    const GuestAddr cookie_ptr = m.arg_ptr(4);
    if (clsid_ptr == 0 || class_object == 0 || cookie_ptr == 0 ||
        !m_guest_call) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    auto clsid = m.read_struct<Guid>(clsid_ptr);
    if (clsid.is_err()) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    (void)m.write_u32(cookie_ptr, 0);
    (void)guest_iunknown_addref(m, class_object);
    std::lock_guard lock(m_class_objects_mutex);
    const u32 cookie = m_next_class_object_cookie++;
    const bool suspended = (flags & 0x4u) != 0; // REGCLS_SUSPENDED
    std::unique_ptr<ipc::ComClassRegistration> shared_registration;
    if (!m_capsule_root.empty()) {
        ipc::ComClassId class_id{};
        static_assert(sizeof(class_id) == sizeof(Guid));
        std::memcpy(class_id.data(), &clsid.value(), sizeof(Guid));
        shared_registration = std::make_unique<ipc::ComClassRegistration>(
            m_capsule_root, class_id, cookie, class_object, context, flags,
            m.cpu_is_64bit() ? 8u : 4u, suspended);
    }
    m_class_objects.emplace(cookie, ClassObjectRegistration{
        clsid.value(), class_object, context, flags, suspended,
        std::move(shared_registration),
        // The registering thread's TEB identifies its apartment.
        m.has_cpu() ? static_cast<GuestAddr>(m.cpu_is_64bit()
                                                 ? m.cpu()->seg.gs_desc.base
                                                 : m.cpu()->seg.fs_desc.base)
                    : GuestAddr{0}});
    ipc::ipc_log(
        "CoRegisterClassObject clsid=%s object=0x%llx context=0x%x "
        "flags=0x%x cookie=%u suspended=%d",
        format_guid(clsid.value()).c_str(),
        static_cast<unsigned long long>(class_object), context, flags, cookie,
        suspended ? 1 : 0);
    if (m.write_u32(cookie_ptr, cookie).is_err()) {
        m_class_objects.erase(cookie);
        guest_iunknown_release(m, class_object);
        m.set_return(com::E_INVALIDARG);
        return;
    }
    m.set_return(com::S_OK);
}

void ComCoreManager::impl_CoRevokeClassObject(Marshaler& m) {
    const u32 cookie = static_cast<u32>(m.arg(0));
    GuestAddr class_object = 0;
    {
        std::lock_guard lock(m_class_objects_mutex);
        auto found = m_class_objects.find(cookie);
        if (found == m_class_objects.end()) {
            m.set_return(com::E_INVALIDARG);
            return;
        }
        class_object = found->second.class_object;
        if (found->second.borrow.use_count() > 1) {
            found->second.borrow->release_pending = true;
            class_object = 0; // last active class-object retrieval releases it
        }
        m_class_objects.erase(found);
    }
    if (class_object) guest_iunknown_release(m, class_object);
    m.set_return(com::S_OK);
}

} // namespace vitreo::winapi::ole32
