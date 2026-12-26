// SPDX-License-Identifier: LGPL-2.1-only

/// @file ole_stream_persistence.cpp
/// @brief Object persistence to a stream: OleSaveToStream, OleLoadFromStream
/// and WriteClassStm.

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

void ComCoreManager::impl_OleSaveToStream(Marshaler& m) {
    using hresult::E_NOTIMPL;
    using hresult::E_OUTOFMEMORY;
    constexpr u32 OLE_E_BLANK = 0x80040007u;
    constexpr u32 STG_E_INVALIDPOINTER = 0x80030009u;

    const GuestAddr persist = m.arg_ptr(0);
    const GuestAddr stream = m.arg_ptr(1);
    if (persist == 0) {
        m.set_return(OLE_E_BLANK);
        return;
    }
    if (stream == 0) {
        m.set_return(STG_E_INVALIDPOINTER);
        return;
    }
    if (!m_guest_call) {
        m.set_return(E_NOTIMPL);
        return;
    }

    const GuestAddr clsid = co_task_mem_alloc_guest(sizeof(Guid));
    if (clsid == 0) {
        m.set_return(E_OUTOFMEMORY);
        return;
    }
    const usize pointer_size = m.cpu_is_64bit() ? 8u : 4u;
    auto method_at = [&](GuestAddr object, usize slot) -> GuestAddr {
        const auto vtable = m.read_ptr(object);
        if (!vtable.is_ok() || vtable.value() == 0) return 0;
        const auto method = m.read_ptr(
            static_cast<GuestAddr>(vtable.value()) + slot * pointer_size);
        return method.is_ok()
            ? static_cast<GuestAddr>(method.value())
            : 0;
    };
    auto failed = [](u32 hr) { return (hr & 0x80000000u) != 0; };

    const GuestAddr get_class_id = method_at(persist, 3);
    const GuestAddr write = method_at(stream, 4);
    const GuestAddr save = method_at(persist, 6);
    if (get_class_id == 0 || write == 0 || save == 0) {
        co_task_mem_free_guest(clsid);
        m.set_return(com::E_INVALIDARG);
        return;
    }

    const u64 get_class_args[2] = {persist, clsid};
    u32 hr = static_cast<u32>(m_guest_call(
        get_class_id, get_class_args, 2, m.cpu_is_64bit()));
    if (!failed(hr)) {
        const u64 write_args[4] = {stream, clsid, sizeof(Guid), 0};
        hr = static_cast<u32>(m_guest_call(
            write, write_args, 4, m.cpu_is_64bit()));
    }
    if (!failed(hr)) {
        const u64 save_args[3] = {persist, stream, 1};
        hr = static_cast<u32>(m_guest_call(
            save, save_args, 3, m.cpu_is_64bit()));
    }
    co_task_mem_free_guest(clsid);
    VITREO_TRACE(
        "[ole32] OleSaveToStream(persist=0x%llx, stream=0x%llx) "
        "-> 0x%08x\n",
        static_cast<unsigned long long>(persist),
        static_cast<unsigned long long>(stream), hr);
    m.set_return(hr);
}

void ComCoreManager::impl_WriteClassStm(Marshaler& m) {
    constexpr u32 STG_E_INVALIDPOINTER = 0x80030009u;
    const GuestAddr stream = m.arg_ptr(0);
    const GuestAddr clsid = m.arg_ptr(1);
    if (stream == 0 || clsid == 0 || !m_guest_call) {
        m.set_return(STG_E_INVALIDPOINTER);
        return;
    }
    const auto vtable = m.read_ptr(stream);
    if (vtable.is_err() || vtable.value() == 0) {
        m.set_return(STG_E_INVALIDPOINTER);
        return;
    }
    const usize pointer_size = m.cpu_is_64bit() ? 8u : 4u;
    const auto write = m.read_ptr(
        static_cast<GuestAddr>(vtable.value()) + 4 * pointer_size);
    if (write.is_err() || write.value() == 0) {
        m.set_return(STG_E_INVALIDPOINTER);
        return;
    }
    const u64 args[4] = {stream, clsid, sizeof(Guid), 0};
    const u32 hr = static_cast<u32>(m_guest_call(
        static_cast<GuestAddr>(write.value()), args, 4, m.cpu_is_64bit()));
    VITREO_TRACE("[ole32] WriteClassStm(stream=0x%llx) -> 0x%08x\n",
                 static_cast<unsigned long long>(stream), hr);
    m.set_return(hr);
}

void ComCoreManager::impl_OleLoadFromStream(Marshaler& m) {
    using hresult::E_NOTIMPL;
    using hresult::E_OUTOFMEMORY;
    constexpr u32 STG_E_INVALIDPOINTER = 0x80030009u;

    const GuestAddr stream = m.arg_ptr(0);
    const GuestAddr requested_iid = m.arg_ptr(1);
    const GuestAddr out_ptr = m.arg_ptr(2);
    if (stream == 0 || requested_iid == 0 || out_ptr == 0) {
        m.set_return(STG_E_INVALIDPOINTER);
        return;
    }
    (void)m.write_ptr(out_ptr, 0);
    if (!m_guest_call || m_thunks == nullptr) {
        m.set_return(E_NOTIMPL);
        return;
    }

    const usize pointer_size = m.cpu_is_64bit() ? 8u : 4u;
    const GuestAddr scratch = co_task_mem_alloc_guest(32 + pointer_size);
    if (scratch == 0) {
        m.set_return(E_OUTOFMEMORY);
        return;
    }
    const GuestAddr clsid = scratch;
    const GuestAddr persist_iid = scratch + 16;
    const GuestAddr persist_out = scratch + 32;
    const std::array<u8, 16> zero_clsid{};
    (void)m.memory().write_bytes(clsid, zero_clsid.data(), zero_clsid.size());
    (void)m.write_struct<Guid>(persist_iid, kIID_IPersistStream);
    (void)m.write_ptr(persist_out, 0);

    auto method_at = [&](GuestAddr object, usize slot) -> GuestAddr {
        const auto vtable = m.read_ptr(object);
        if (!vtable.is_ok() || vtable.value() == 0) return 0;
        const auto method = m.read_ptr(
            static_cast<GuestAddr>(vtable.value()) + slot * pointer_size);
        return method.is_ok()
            ? static_cast<GuestAddr>(method.value())
            : 0;
    };
    auto failed = [](u32 hr) { return (hr & 0x80000000u) != 0; };

    const GuestAddr read = method_at(stream, 3);
    if (read == 0) {
        co_task_mem_free_guest(scratch);
        m.set_return(com::E_INVALIDARG);
        return;
    }
    const u64 read_args[4] = {stream, clsid, sizeof(Guid), 0};
    u32 hr = static_cast<u32>(m_guest_call(
        read, read_args, 4, m.cpu_is_64bit()));
    if (hr != com::S_OK) {
        co_task_mem_free_guest(scratch);
        m.set_return(hr);
        return;
    }

    const auto loaded_clsid = m.read_struct<Guid>(clsid);
    if (loaded_clsid.is_err()) {
        co_task_mem_free_guest(scratch);
        m.set_return(STG_E_INVALIDPOINTER);
        return;
    }
    if (std::memcmp(&loaded_clsid.value(), zero_clsid.data(),
                    zero_clsid.size()) == 0) {
        co_task_mem_free_guest(scratch);
        m.set_return(com::S_OK);
        return;
    }

    const auto co_create =
        m_thunks->get_thunk_address("ole32.dll", "CoCreateInstance");
    if (co_create.is_err()) {
        co_task_mem_free_guest(scratch);
        m.set_return(com::CLASS_E_CLASSNOTAVAILABLE);
        return;
    }
    const u64 create_args[5] = {clsid, 0, 1, persist_iid, persist_out};
    hr = static_cast<u32>(m_guest_call(
        co_create.value(), create_args, 5, m.cpu_is_64bit()));
    const GuestAddr persist = m.read_ptr(persist_out).value_or(0);
    if (failed(hr) || persist == 0) {
        co_task_mem_free_guest(scratch);
        m.set_return(failed(hr) ? hr : com::E_INVALIDARG);
        return;
    }

    const GuestAddr load = method_at(persist, 5);
    if (load == 0) {
        guest_iunknown_release(m, persist);
        co_task_mem_free_guest(scratch);
        m.set_return(com::E_INVALIDARG);
        return;
    }
    const u64 load_args[2] = {persist, stream};
    hr = static_cast<u32>(m_guest_call(
        load, load_args, 2, m.cpu_is_64bit()));
    if (!failed(hr)) {
        hr = guest_iunknown_qi(m, persist, requested_iid, out_ptr);
    }
    guest_iunknown_release(m, persist);
    co_task_mem_free_guest(scratch);
    VITREO_TRACE(
        "[ole32] OleLoadFromStream(stream=0x%llx) -> 0x%08x\n",
        static_cast<unsigned long long>(stream), hr);
    m.set_return(hr);
}

} // namespace vitreo::winapi::ole32
