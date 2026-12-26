// SPDX-License-Identifier: LGPL-2.1-only

/// @file ole_stg_medium.cpp
/// @brief Storage-medium helpers: ReleaseStgMedium and OleDuplicateData.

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

void ComCoreManager::impl_OleDuplicateData(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg(2);
    VITREO_TRACE("[ole32] OleDuplicateData -> 0\n");
    m.set_return(0u);
}

void ComCoreManager::impl_ReleaseStgMedium(Marshaler& m) {
    // void ReleaseStgMedium(STGMEDIUM*)
    // https://learn.microsoft.com/en-us/windows/win32/api/ole2/nf-ole2-releasestgmedium
    // STGMEDIUM: DWORD tymed @0, the handle union @4 (x86) / @8 (x64),
    // pUnkForRelease after it. With pUnkForRelease NULL the receiver owns the
    // medium and it is destroyed per tymed; otherwise only the file name /
    // stream / storage reference is dropped and pUnkForRelease is Released.
    // Measured: tymed reads TYMED_NULL afterwards (s7_ole_probe.expected).
    const GuestAddr medium = m.arg_ptr(0);
    if (medium == 0) return;
    const bool is64 = m.cpu_is_64bit();
    const u32 ptr = is64 ? 8u : 4u;
    const u32 tymed = m.read_u32(medium).value_or(0);
    const GuestAddr handle = static_cast<GuestAddr>(m.read_ptr(medium + ptr).value_or(0));
    const GuestAddr unk = static_cast<GuestAddr>(m.read_ptr(medium + 2 * ptr).value_or(0));
    constexpr u32 TYMED_HGLOBAL = 1, TYMED_FILE = 2, TYMED_ISTREAM = 4,
                  TYMED_ISTORAGE = 8, TYMED_GDI = 16, TYMED_MFPICT = 32,
                  TYMED_ENHMF = 64;
    const bool receiver_owns = unk == 0;
    switch (tymed) {
    case TYMED_HGLOBAL:
        if (receiver_owns && handle != 0 && m_globals != nullptr) {
            (void)m_globals->global_free(handle);
        }
        break;
    case TYMED_GDI:
        if (receiver_owns && handle != 0) {
            (void)call_guest_export(m, "gdi32.dll", "DeleteObject", {handle});
        }
        break;
    case TYMED_ENHMF:
        if (receiver_owns && handle != 0) {
            (void)call_guest_export(m, "gdi32.dll", "DeleteEnhMetaFile", {handle});
        }
        break;
    case TYMED_MFPICT:
        // METAFILEPICT {LONG mm, xExt, yExt; HMETAFILE hMF}: hMF at 12/16.
        if (receiver_owns && handle != 0 && m_globals != nullptr) {
            const u64 pict = m_globals->global_lock(handle);
            if (pict != 0) {
                const u64 hmf = m.read_ptr(pict + (is64 ? 16u : 12u)).value_or(0);
                (void)m_globals->global_unlock(handle);
                if (hmf != 0) {
                    (void)call_guest_export(m, "gdi32.dll", "DeleteMetaFile", {hmf});
                }
            }
            (void)m_globals->global_free(handle);
        }
        break;
    case TYMED_FILE:
        if (handle != 0) {
            if (receiver_owns) {
                (void)call_guest_export(m, "kernel32.dll", "DeleteFileW", {handle});
            }
            co_task_mem_free_guest(handle);
        }
        break;
    case TYMED_ISTREAM:
    case TYMED_ISTORAGE:
        guest_iunknown_release(m, handle);
        break;
    default:
        break;
    }
    guest_iunknown_release(m, unk);
    (void)m.write_u32(medium, 0);  // TYMED_NULL
}

} // namespace vitreo::winapi::ole32
