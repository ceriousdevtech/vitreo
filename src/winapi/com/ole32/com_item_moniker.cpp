// SPDX-License-Identifier: LGPL-2.1-only

/// @file com_item_moniker.cpp
/// @brief The item moniker created by CreateItemMoniker and its IMoniker methods.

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
#include <vitreo/com_iids.hpp>

namespace vitreo::winapi::inline ole32 {

void ComCoreManager::impl_CreateItemMoniker(Marshaler& m) {
    const GuestAddr delimiter_ptr = m.arg_ptr(0);
    const GuestAddr item_ptr = m.arg_ptr(1);
    const GuestAddr out_ptr = m.arg_ptr(2);
    if (out_ptr == 0 || m_thunks == nullptr) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    (void)m.write_ptr(out_ptr, 0);
    if (delimiter_ptr == 0 || item_ptr == 0) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    auto delimiter = m.read_wide_string(delimiter_ptr);
    auto item = m.read_wide_string(item_ptr);
    if (delimiter.is_err() || item.is_err()) {
        m.set_return(com::E_INVALIDARG);
        return;
    }

    static constexpr std::array<std::string_view, 23> methods{{
        "Vitreo_ItemMoniker_QueryInterface", "Vitreo_ItemMoniker_AddRef",
        "Vitreo_ItemMoniker_Release", "Vitreo_ItemMoniker_GetClassID",
        "Vitreo_ItemMoniker_IsDirty", "Vitreo_ItemMoniker_NotImpl1",
        "Vitreo_ItemMoniker_NotImpl1", "Vitreo_ItemMoniker_NotImpl1",
        "Vitreo_ItemMoniker_NotImpl4", "Vitreo_ItemMoniker_NotImpl4",
        "Vitreo_ItemMoniker_NotImpl4", "Vitreo_ItemMoniker_NotImpl3",
        "Vitreo_ItemMoniker_NotImpl2", "Vitreo_ItemMoniker_IsEqual",
        "Vitreo_ItemMoniker_Hash", "Vitreo_ItemMoniker_NotImpl3",
        "Vitreo_ItemMoniker_NotImpl3", "Vitreo_ItemMoniker_NotImpl1",
        "Vitreo_ItemMoniker_NotImpl2", "Vitreo_ItemMoniker_NotImpl2",
        "Vitreo_ItemMoniker_GetDisplayName", "Vitreo_ItemMoniker_NotImpl5",
        "Vitreo_ItemMoniker_IsSystemMoniker"}};
    const usize pointer_size = m.cpu_is_64bit() ? 8u : 4u;
    const GuestAddr object = co_task_mem_alloc_guest(
        pointer_size * (methods.size() + 1));
    if (object == 0) {
        m.set_return(0x8007000Eu);
        return;
    }
    const GuestAddr vtable = object + pointer_size;
    if (m.write_ptr(object, vtable).is_err()) {
        co_task_mem_free_guest(object);
        m.set_return(com::E_INVALIDARG);
        return;
    }
    for (usize i = 0; i < methods.size(); ++i) {
        auto thunk = m_thunks->get_thunk_address("ole32.dll", methods[i]);
        if (thunk.is_err() ||
            m.write_ptr(vtable + i * pointer_size, thunk.value()).is_err()) {
            co_task_mem_free_guest(object);
            m.set_return(com::E_INVALIDARG);
            return;
        }
    }
    {
        std::lock_guard lock(m_item_monikers_mutex);
        m_item_monikers.emplace(object, ItemMonikerState{
            1, std::move(delimiter.value()), std::move(item.value())});
    }
    if (m.write_ptr(out_ptr, object).is_err()) {
        std::lock_guard lock(m_item_monikers_mutex);
        m_item_monikers.erase(object);
        co_task_mem_free_guest(object);
        m.set_return(com::E_INVALIDARG);
        return;
    }
    m.set_return(com::S_OK);
}

void ComCoreManager::item_moniker_method(Marshaler& m, u32 slot) {
    constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
    using hresult::E_NOTIMPL;
    constexpr Guid IID_IMONIKER{0x0000000Fu, 0, 0,
        {0xC0,0,0,0,0,0,0,0x46}};
    constexpr Guid CLSID_ITEMMONIKER{0x00000304u, 0, 0,
        {0xC0,0,0,0,0,0,0,0x46}};
    const GuestAddr object = m.arg_ptr(0);

    std::unique_lock lock(m_item_monikers_mutex);
    auto found = m_item_monikers.find(object);
    if (found == m_item_monikers.end()) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    ItemMonikerState& state = found->second;
    if (slot == 0) {
        const GuestAddr iid_ptr = m.arg_ptr(1);
        const GuestAddr out_ptr = m.arg_ptr(2);
        auto iid = m.read_struct<Guid>(iid_ptr);
        if (iid.is_err() || out_ptr == 0) {
            m.set_return(com::E_INVALIDARG);
            return;
        }
        if (!guid_equal(iid.value(), IID_IUNKNOWN) &&
            !guid_equal(iid.value(), kIID_IPersist) &&
            !guid_equal(iid.value(), kIID_IPersistStream) &&
            !guid_equal(iid.value(), IID_IMONIKER)) {
            (void)m.write_ptr(out_ptr, 0);
            m.set_return(E_NOINTERFACE_HR);
            return;
        }
        ++state.ref_count;
        (void)m.write_ptr(out_ptr, object);
        m.set_return(com::S_OK);
        return;
    }
    if (slot == 1) {
        m.set_return(++state.ref_count);
        return;
    }
    if (slot == 2) {
        const u32 refs = --state.ref_count;
        if (refs == 0) {
            m_item_monikers.erase(found);
            lock.unlock();
            co_task_mem_free_guest(object);
        }
        m.set_return(refs);
        return;
    }
    if (slot == 3) {
        const GuestAddr clsid_ptr = m.arg_ptr(1);
        const auto result = m.write_struct<Guid>(clsid_ptr, CLSID_ITEMMONIKER);
        m.set_return(result.is_ok() ? com::S_OK : com::E_INVALIDARG);
        return;
    }
    if (slot == 4) {
        m.set_return(com::S_FALSE);
        return;
    }
    if (slot == 13) {
        auto other = m_item_monikers.find(m.arg_ptr(1));
        if (other == m_item_monikers.end()) {
            m.set_return(com::S_FALSE);
            return;
        }
        const std::string display = state.delimiter + state.item;
        const std::string other_display =
            other->second.delimiter + other->second.item;
        const bool equal = display.size() == other_display.size() &&
            std::equal(display.begin(), display.end(), other_display.begin(),
                [](char left, char right) {
                    return std::tolower(static_cast<unsigned char>(left)) ==
                           std::tolower(static_cast<unsigned char>(right));
                });
        m.set_return(equal ? com::S_OK : com::S_FALSE);
        return;
    }
    if (slot == 14) {
        const GuestAddr hash_ptr = m.arg_ptr(1);
        u32 hash = 2166136261u;
        for (char character : state.delimiter + state.item) {
            const auto byte = static_cast<unsigned char>(character);
            hash ^= static_cast<u8>(std::tolower(byte));
            hash *= 16777619u;
        }
        const auto result = m.write_u32(hash_ptr, hash);
        m.set_return(result.is_ok() ? com::S_OK : com::E_INVALIDARG);
        return;
    }
    if (slot == 20) {
        const GuestAddr out_ptr = m.arg_ptr(3);
        if (out_ptr == 0) {
            m.set_return(com::E_INVALIDARG);
            return;
        }
        (void)m.write_ptr(out_ptr, 0);
        const std::string display = state.delimiter + state.item;
        const GuestAddr buffer = co_task_mem_alloc_guest(
            (display.size() + 1) * sizeof(u16));
        if (buffer == 0) {
            m.set_return(0x8007000Eu);
            return;
        }
        if (m.write_wide_string(buffer, display).is_err() ||
            m.write_ptr(out_ptr, buffer).is_err()) {
            co_task_mem_free_guest(buffer);
            m.set_return(com::E_INVALIDARG);
            return;
        }
        m.set_return(com::S_OK);
        return;
    }
    if (slot == 22) {
        const auto result = m.write_u32(m.arg_ptr(1), 4u);
        m.set_return(result.is_ok() ? com::S_OK : com::E_INVALIDARG);
        return;
    }
    m.set_return(E_NOTIMPL);
}

} // namespace vitreo::winapi::ole32
