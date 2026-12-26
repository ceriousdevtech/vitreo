// SPDX-License-Identifier: LGPL-2.1-only

/// @file gdi32_d3dkmt_exports.cpp
/// @brief D3DKMT adapter exports.
///
/// D3DKMTOpenAdapterFromGdiDisplayName .. D3DKMTEnumAdapters: the
/// kernel-mode thunk entry points that identify the Metal adapter to the
/// guest and report no further WDDM adapters.
///
/// One of the section registrars split out of make_gdi32_exports
/// (gdi32_registration.cpp); see gdi32_registration_internal.hpp. The entries
/// are pushed in their original order.

#include "winapi/graphics/gdi32/gdi32_registration_internal.hpp"
#include "winapi/common/display_device_identity.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/nt_status.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "ipc/process_handle.hpp"

#include <vitreo/guid.hpp>

#include <array>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <unistd.h>
#include <utility>

namespace vitreo::winapi::inline gdi32 {

namespace {

namespace d3dkmt_exports {

using nt_status::STATUS_INVALID_PARAMETER;
using nt_status::STATUS_NO_MEMORY;
using nt_status::STATUS_NOT_SUPPORTED;
using nt_status::STATUS_SUCCESS;

// KMTQUERYADAPTERINFOTYPE and D3DKMT_DRIVERVERSION. The oracle replay
// checks the query numbers, output layouts and WDDM version.
constexpr u32 KMTQAITYPE_UMDRIVERNAME = 1;
constexpr u32 KMTQAITYPE_ADAPTERGUID = 4;
constexpr u32 KMTQAITYPE_ADAPTERADDRESS = 6;
constexpr u32 KMTQAITYPE_CHECKDRIVERUPDATESTATUS = 11;
constexpr u32 KMTQAITYPE_DRIVERVERSION = 13;
constexpr u32 KMT_DRIVERVERSION_WDDM_3_2 = 3200;
constexpr u32 KMTUMDVERSION_DX12 = 3;
constexpr u32 UMD_FILENAME_INFO_SIZE = sizeof(u32) + 260 * sizeof(char16_t);
constexpr char16_t UMD_FILENAME[] = u"d3d10warp.dll";

// UUIDv5 in the OID namespace of ROOT\VITREO_METAL\0000. All opens
// of the virtual adapter report the same identity.
constexpr auto ADAPTER_GUID = guid_to_le_bytes(Guid{
    0x515cbcd7, 0x6d17, 0x5be8, {0xb3, 0xfb, 0xf0, 0x46, 0xf9, 0x41, 0x6a, 0xb7}});

struct D3dkmtCtx {
    D3dkmtCtx(GdiManager& manager, std::function<std::string()> provider)
        : gdi(manager), display_adapter_name_provider(std::move(provider)) {}

    GdiManager& gdi;
    std::function<std::string()> display_adapter_name_provider;
    std::mutex mutex;
    std::unordered_set<u32> adapters;
    u32 next_adapter = 0x4D544C01u;
    /// D3DKMTSetProcessSchedulingPriorityClass, by host pid.
    std::unordered_map<u32, u32> scheduling_class;
};

void write_adapter_identity(D3dkmtCtx& c, Marshaler& m, GuestAddr structure,
                            u32 handle_offset, bool has_source) {
    if (structure == 0 || c.display_adapter_name_provider().empty()) {
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    std::lock_guard lock(c.mutex);
    if (c.next_adapter == 0) {
        m.set_return(STATUS_NO_MEMORY);
        return;
    }
    const u32 adapter = c.next_adapter++;
    const std::array identity{adapter, display_device_identity::ADAPTER_LUID_LOW,
                              display_device_identity::ADAPTER_LUID_HIGH, 0u};
    const usize field_count = has_source ? identity.size() : identity.size() - 1;
    if (m.memory().write_bytes(structure + handle_offset,
            reinterpret_cast<const Byte*>(identity.data()), field_count * sizeof(u32)).is_err()) {
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    c.adapters.insert(adapter);
    m.set_return(STATUS_SUCCESS);
}

void gdi32_D3DKMTOpenAdapterFromGdiDisplayName(Marshaler& m, D3dkmtCtx& c) {
    write_adapter_identity(c, m, m.arg_ptr(0), 32 * sizeof(char16_t), true);
}

void gdi32_D3DKMTOpenAdapterFromDeviceName(Marshaler& m, D3dkmtCtx& c) {
    write_adapter_identity(c, m, m.arg_ptr(0), m.cpu_is_64bit() ? 8u : 4u, false);
}

void gdi32_D3DKMTOpenAdapterFromHdc(Marshaler& m, D3dkmtCtx& c) {
    const GuestAddr structure = m.arg_ptr(0);
    const auto hdc = m.read_ptr(structure);
    if (structure == 0 || hdc.is_err()) {
        if (!m.raise_access_violation(false, structure)) {
            m.set_return(STATUS_INVALID_PARAMETER);
        }
        return;
    }
    const u32 handle_offset = m.cpu_is_64bit() ? 8u : 4u;
    if (!c.gdi.has_dc(static_cast<Handle>(hdc.value()))) {
        constexpr std::array<u32, 4> zero{};
        (void)m.memory().write_bytes(structure + handle_offset,
            reinterpret_cast<const Byte*>(zero.data()), sizeof(zero));
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    write_adapter_identity(c, m, structure, handle_offset, true);
}

void gdi32_D3DKMTCloseAdapter(Marshaler& m, D3dkmtCtx& c) {
    const GuestAddr close = m.arg_ptr(0);
    const auto adapter = m.memory().read_u32(close);
    if (close == 0 || adapter.is_err()) {
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    std::lock_guard lock(c.mutex);
    m.set_return(c.adapters.erase(adapter.value()) ? STATUS_SUCCESS
                                                   : STATUS_INVALID_PARAMETER);
}

constexpr u32 adapter_info_size(u32 type) {
    switch (type) {
        case KMTQAITYPE_UMDRIVERNAME: return UMD_FILENAME_INFO_SIZE;
        case KMTQAITYPE_ADAPTERGUID: return sizeof(Guid);
        case KMTQAITYPE_ADAPTERADDRESS: return 3 * sizeof(u32);
        case KMTQAITYPE_CHECKDRIVERUPDATESTATUS:
        case KMTQAITYPE_DRIVERVERSION: return sizeof(u32);
        default: return 0;
    }
}

u32 write_adapter_info(Marshaler& m, u32 type, GuestAddr data) {
    bool wrote = false;
    switch (type) {
        case KMTQAITYPE_UMDRIVERNAME: {
            const auto version = m.memory().read_u32(data);
            if (version.is_err() || version.value() > KMTUMDVERSION_DX12) {
                return STATUS_INVALID_PARAMETER;
            }
            wrote = m.memory().write_bytes(data + sizeof(u32),
                reinterpret_cast<const Byte*>(UMD_FILENAME), sizeof(UMD_FILENAME)).is_ok();
            break;
        }
        case KMTQAITYPE_ADAPTERGUID:
            wrote = m.memory().write_bytes(data, ADAPTER_GUID.data(), ADAPTER_GUID.size()).is_ok();
            break;
        case KMTQAITYPE_ADAPTERADDRESS: {
            constexpr std::array address{display_device_identity::VIRTUAL_BUS_NUMBER,
                                         display_device_identity::VIRTUAL_DEVICE_NUMBER,
                                         display_device_identity::VIRTUAL_FUNCTION_NUMBER};
            wrote = m.memory().write_bytes(data,
                reinterpret_cast<const Byte*>(address.data()), sizeof(address)).is_ok();
            break;
        }
        case KMTQAITYPE_CHECKDRIVERUPDATESTATUS:
            wrote = m.write_u32(data, 0u).is_ok();
            break;
        case KMTQAITYPE_DRIVERVERSION:
            wrote = m.write_u32(data, KMT_DRIVERVERSION_WDDM_3_2).is_ok();
            break;
    }
    return wrote ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

void gdi32_D3DKMTQueryAdapterInfo(Marshaler& m, D3dkmtCtx& c) {
    const GuestAddr query = m.arg_ptr(0);
    if (query == 0) {
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    const auto adapter = m.memory().read_u32(query);
    const auto type = m.memory().read_u32(query + 4);
    const auto data = m.read_ptr(query + 8);
    const auto data_size = m.memory().read_u32(query + (m.cpu_is_64bit() ? 16u : 12u));
    if (adapter.is_err() || type.is_err() || data.is_err() || data_size.is_err()) {
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    std::lock_guard lock(c.mutex);
    if (!c.adapters.contains(adapter.value())) {
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    const u32 size = adapter_info_size(type.value());
    if (size == 0) {
        VITREO_TRACE("[gdi32] D3DKMTQueryAdapterInfo unsupported type=%u\n", type.value());
        m.set_return(STATUS_NOT_SUPPORTED);
        return;
    }
    if (size != data_size.value() || data.value() == 0 ||
        !m.memory().guest_can_write(data.value(), size)) {
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    m.set_return(write_adapter_info(m, type.value(), data.value()));
}

void gdi32_D3DKMTQueryStatistics(Marshaler& m) {
    const GuestAddr query = m.arg_ptr(0);
    const auto type = m.memory().read_u32(query);
    const auto adapter = m.memory().read_u32(query + 4);
    VITREO_TRACE(
        "[gdi32] D3DKMTQueryStatistics type=%u adapter=0x%x "
        "-> STATUS_NOT_SUPPORTED\n",
        type.is_ok() ? type.value() : 0u,
        adapter.is_ok() ? adapter.value() : 0u);
    m.set_return(STATUS_NOT_SUPPORTED);
}

// D3DKMTEnumAdapters2(D3DKMT_ENUMADAPTERS2*): report zero WDDM adapters.
// The Vulkan loader probes this before falling back to ICD enumeration
// (VK_ICD_FILENAMES / Khronos registry). Returning SUCCESS with
// NumAdapters=0 is right on a software-only path and avoids the loader
// treating a missing export as a crashy function pointer.
void gdi32_D3DKMTEnumAdapters2(Marshaler& m) {
    const GuestAddr info = m.arg_ptr(0);
    if (info == 0) {
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    // struct { ULONG NumAdapters; D3DKMT_ADAPTERINFO* pAdapters; }
    if (m.write_u32(info, 0).is_err()) {
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    VITREO_TRACE("[gdi32] D3DKMTEnumAdapters2 -> 0 adapters\n");
    m.set_return(STATUS_SUCCESS);
}

void gdi32_D3DKMTEnumAdapters(Marshaler& m) {
    const GuestAddr info = m.arg_ptr(0);
    if (info == 0) {
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    // D3DKMT_ENUMADAPTERS: ULONG NumAdapters; D3DKMT_ADAPTERINFO Adapters[16]
    if (m.write_u32(info, 0).is_err()) {
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    VITREO_TRACE("[gdi32] D3DKMTEnumAdapters -> 0 adapters\n");
    m.set_return(STATUS_SUCCESS);
}

// NTSTATUS D3DKMTOpenAdapterFromLuid(D3DKMT_OPENADAPTERFROMLUID*):
// { LUID AdapterLuid; D3DKMT_HANDLE hAdapter; }. The one Metal adapter has
// display_device_identity's LUID (what DXGI and the other D3DKMT opens
// report); any other LUID, and a NULL argument, is STATUS_INVALID_PARAMETER
// with hAdapter untouched (measured on Windows: open_luid bogus / zero / null).
void gdi32_D3DKMTOpenAdapterFromLuid(Marshaler& m, D3dkmtCtx& c) {
    const GuestAddr arg = m.arg_ptr(0);
    const auto low = m.memory().read_u32(arg);
    const auto high = m.memory().read_u32(arg + 4);
    if (arg == 0 || low.is_err() || high.is_err() ||
        low.value() != display_device_identity::ADAPTER_LUID_LOW ||
        high.value() != display_device_identity::ADAPTER_LUID_HIGH ||
        c.display_adapter_name_provider().empty()) {
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    std::lock_guard lock(c.mutex);
    if (c.next_adapter == 0) {
        m.set_return(STATUS_NO_MEMORY);
        return;
    }
    const u32 adapter = c.next_adapter++;
    if (m.write_u32(arg + 8, adapter).is_err()) {
        m.set_return(STATUS_INVALID_PARAMETER);
        return;
    }
    c.adapters.insert(adapter);
    m.set_return(STATUS_SUCCESS);
}

// The process a D3DKMT process-scheduling call names. Measured: NULL or an
// unknown handle is STATUS_INVALID_HANDLE, a thread handle (GetCurrentThread
// included) STATUS_OBJECT_TYPE_MISMATCH, and a handle without
// PROCESS_SET_INFORMATION STATUS_ACCESS_DENIED for Set and Get alike.
u32 scheduling_process(Marshaler& m, D3dkmtCtx& c, u32& pid) {
    constexpr u32 STATUS_INVALID_HANDLE = 0xC0000008u;
    constexpr u32 STATUS_ACCESS_DENIED = 0xC0000022u;
    constexpr u32 STATUS_OBJECT_TYPE_MISMATCH = 0xC0000024u;
    constexpr u32 PROCESS_SET_INFORMATION = 0x0200u;
    const auto handle = static_cast<Handle>(m.arg(0));
    if (handle == 0xFFFFFFFFu) { pid = static_cast<u32>(::getpid()); return STATUS_SUCCESS; }
    if (handle == 0xFFFFFFFEu) return STATUS_OBJECT_TYPE_MISMATCH;
    HandleTable& table = c.gdi.handles();
    const HandleType type = table.get_type(handle);
    if (type == HandleType::Thread) return STATUS_OBJECT_TYPE_MISMATCH;
    if (type != HandleType::Process) return STATUS_INVALID_HANDLE;
    const u32 access = table.get_access(handle);
    if (access != HandleAccess::All && (access & PROCESS_SET_INFORMATION) == 0) return STATUS_ACCESS_DENIED;
    const auto* process = static_cast<ipc::ProcessObject*>(table.get(handle, HandleType::Process));
    if (process == nullptr) return STATUS_INVALID_HANDLE;
    pid = static_cast<u32>(process->pid);
    return STATUS_SUCCESS;
}

// NTSTATUS D3DKMTSetProcessSchedulingPriorityClass(HANDLE,
//     D3DKMT_SCHEDULINGPRIORITYCLASS): IDLE (0) .. REALTIME (5); any other
// value is STATUS_INVALID_PARAMETER with the class unchanged (measured
// setprio -1 / 6). The class is the process's GPU scheduling priority, which
// D3DKMTGetProcessSchedulingPriorityClass reads back (NORMAL until set).
// Metal exposes no per-process GPU priority, so the recorded class has no
// further effect on how this process's command buffers are scheduled.
void gdi32_D3DKMTSetProcessSchedulingPriorityClass(Marshaler& m, D3dkmtCtx& c) {
    const i32 value = static_cast<i32>(m.arg32(1));
    u32 pid = 0;
    const u32 status = scheduling_process(m, c, pid);
    if (status != STATUS_SUCCESS) { m.set_return(status); return; }
    if (value < 0 || value > 5) { m.set_return(STATUS_INVALID_PARAMETER); return; }
    std::lock_guard lock(c.mutex);
    c.scheduling_class[pid] = static_cast<u32>(value);
    m.set_return(STATUS_SUCCESS);
}

// NTSTATUS D3DKMTGetProcessSchedulingPriorityClass(HANDLE,
//     D3DKMT_SCHEDULINGPRIORITYCLASS*): a NULL out pointer is
// STATUS_INVALID_PARAMETER (measured getprio null_out).
void gdi32_D3DKMTGetProcessSchedulingPriorityClass(Marshaler& m, D3dkmtCtx& c) {
    constexpr u32 kNormal = 2;
    const GuestAddr out = m.arg_ptr(1);
    u32 pid = 0;
    const u32 status = scheduling_process(m, c, pid);
    if (status != STATUS_SUCCESS) { m.set_return(status); return; }
    if (out == 0) { m.set_return(STATUS_INVALID_PARAMETER); return; }
    u32 value = kNormal;
    {
        std::lock_guard lock(c.mutex);
        if (const auto it = c.scheduling_class.find(pid); it != c.scheduling_class.end()) value = it->second;
    }
    m.set_return(m.write_u32(out, value).is_ok() ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER);
}

constexpr ExportRow<D3dkmtCtx> kD3dkmtExports[] = {
    row<D3dkmtCtx, gdi32_D3DKMTOpenAdapterFromGdiDisplayName>("D3DKMTOpenAdapterFromGdiDisplayName", 0, 4),
    row<D3dkmtCtx, gdi32_D3DKMTOpenAdapterFromDeviceName>("D3DKMTOpenAdapterFromDeviceName", 0, 4),
    row<D3dkmtCtx, gdi32_D3DKMTOpenAdapterFromHdc>("D3DKMTOpenAdapterFromHdc", 0, 4),
    row<D3dkmtCtx, gdi32_D3DKMTCloseAdapter>("D3DKMTCloseAdapter", 0, 4),
    row<D3dkmtCtx, gdi32_D3DKMTQueryAdapterInfo>("D3DKMTQueryAdapterInfo", 0, 4),
    row<D3dkmtCtx, gdi32_D3DKMTQueryStatistics>("D3DKMTQueryStatistics", 0, 4),
    row<D3dkmtCtx, gdi32_D3DKMTEnumAdapters2>("D3DKMTEnumAdapters2", 0, 4),
    row<D3dkmtCtx, gdi32_D3DKMTEnumAdapters>("D3DKMTEnumAdapters", 0, 4),
    row<D3dkmtCtx, gdi32_D3DKMTOpenAdapterFromLuid>("D3DKMTOpenAdapterFromLuid", 0, 4),
    row<D3dkmtCtx, gdi32_D3DKMTSetProcessSchedulingPriorityClass>("D3DKMTSetProcessSchedulingPriorityClass", 0, 8),
    row<D3dkmtCtx, gdi32_D3DKMTGetProcessSchedulingPriorityClass>("D3DKMTGetProcessSchedulingPriorityClass", 0, 8),
};

}  // namespace d3dkmt_exports

}  // namespace

void add_gdi32_d3dkmt_exports(
    DllExports& exports, GdiManager& gdi,
    std::function<std::string()> display_adapter_name_provider) {
    append_rows(exports, d3dkmt_exports::kD3dkmtExports,
                std::make_shared<d3dkmt_exports::D3dkmtCtx>(
                    gdi, std::move(display_adapter_name_provider)));
}

}  // namespace vitreo::winapi::gdi32
