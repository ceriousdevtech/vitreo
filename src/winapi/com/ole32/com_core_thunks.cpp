// SPDX-License-Identifier: LGPL-2.1-only
/// @file com_core_thunks.cpp
/// @brief ole32 thunk registration: create_com_core_thunks() drives the ordered
/// append_com_*_thunks() slices (this file and com_core_thunks_*.cpp) and the
/// filter-graph and WIC appenders, then applies the WASAPI diagnostic
/// wrapper.

#include "com_core.hpp"
#include "filter_graph.hpp"
#include "wic.hpp"
#include "dxdiag_provider.hpp"
#include "drag_drop_helper.hpp"
#include "wmi_provider.hpp"
#include "wmi_utilities.hpp"
#include "system_device_enum.hpp"
#include "filter_mapper.hpp"
#include "com_system_monikers.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/com/rpcrt4/rpcrt4.hpp"
#include "com_core_thunks_internal.hpp"
#include "ole_guid_internal.hpp"
#include "winapi/com/com_switches.hpp"

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <set>
#include <string>

namespace vitreo::winapi::inline ole32 {

#include "winapi/com/ole32/com_factory_contract.inc"

// =============================================================================
// Thunk Registration
// =============================================================================

DllExports create_com_core_thunks(ComCoreManager& mgr) {
    DllExports exports;
    exports.entries.reserve(11);

    append_com_lifecycle_thunks(exports, mgr);
    append_com_remote_proxy_thunks(exports, mgr);
    append_com_object_vtable_thunks(exports, mgr);
    append_com_completion_thunks(exports, mgr);
    append_com_network_thunks(exports, mgr);
    append_com_audio_thunks(exports, mgr);
    append_com_shelllink_thunks(exports, mgr);
    append_filter_graph_thunks(exports, mgr);
    append_wic_thunks(exports, mgr);
    append_dxdiag_thunks(exports, mgr);
    append_drag_drop_helper_thunks(exports, mgr);
    append_wmi_thunks(exports, mgr);
    append_wmi_utility_thunks(exports, mgr);
    append_devenum_thunks(exports, mgr);
    append_filter_mapper_thunks(exports, mgr);
    append_system_moniker_thunks(exports, mgr);
    append_com_memory_stream_thunks(exports, mgr);
    append_com_runtime_thunks(exports, mgr);
    append_com_guid_string_thunks(exports, mgr);
    append_com_ole_stub_thunks(exports, mgr);

    if (switches::com::wasapi_diag.read_now()) {
        for (auto& entry : exports.entries) {
            const std::string& name = entry.name;
            if (name.rfind("Vitreo_Audio", 0) != 0 &&
                name.rfind("Vitreo_MMDevice", 0) != 0) {
                continue;
            }
            auto calls = std::make_shared<std::atomic<u32>>(0u);
            entry.handler = [inner = std::move(entry.handler), name,
                             calls](Marshaler& m) {
                const u64 a1 = m.arg(1), a2 = m.arg(2), a3 = m.arg(3);
                inner(m);
                const u32 n = calls->fetch_add(1u) + 1u;
                if (n <= 12u || (n & (n - 1u)) == 0u) {
                    std::fprintf(stderr,
                                 "[wasapi-diag] %s #%u a1=0x%llx a2=0x%llx "
                                 "a3=0x%llx -> 0x%08llx\n",
                                 name.c_str(), n,
                                 static_cast<unsigned long long>(a1),
                                 static_cast<unsigned long long>(a2),
                                 static_cast<unsigned long long>(a3),
                                 static_cast<unsigned long long>(
                                     m.cpu() ? m.cpu()->gpr.rax & 0xFFFFFFFFu
                                             : 0u));
                }
            };
        }
    }

    return exports;
}

namespace {

// CoInitialize (1 arg, stdcall_bytes=4)
void ole32_CoInitialize(Marshaler& m, ComCoreManager& mgr) {
            u32 hr = mgr.co_initialize(m);
            m.set_return(hr);
}

// CoInitializeEx (2 args, stdcall_bytes=8)
void ole32_CoInitializeEx(Marshaler& m, ComCoreManager& mgr) {
            u32 coinit = static_cast<u32>(m.arg(1));
            u32 hr = mgr.co_initialize_ex(m, coinit);
            m.set_return(hr);
}

// CoUninitialize (0 args, stdcall_bytes=0)
void ole32_CoUninitialize(Marshaler& m, ComCoreManager& mgr) {
            mgr.co_uninitialize(m);
}

void ole32_CoIncrementMTAUsage(Marshaler& m, ComCoreManager& mgr) {
            const GuestAddr cookie_ptr = m.arg_ptr(0);
            if (cookie_ptr == 0 || m.write_ptr(cookie_ptr, 0).is_err()) {
                m.set_return(com::E_INVALIDARG);
                return;
            }
            GuestAddr cookie = 0;
            const u32 hr = mgr.co_increment_mta_usage(&cookie);
            if (hr == com::S_OK && m.write_ptr(cookie_ptr, cookie).is_err()) {
                (void)mgr.co_decrement_mta_usage(cookie);
                m.set_return(com::E_INVALIDARG);
                return;
            }
            m.set_return(hr);
}

void ole32_CoDecrementMTAUsage(Marshaler& m, ComCoreManager& mgr) {
            m.set_return(mgr.co_decrement_mta_usage(m.arg_ptr(0)));
}

void ole32_CoAddRefServerProcess(Marshaler& m, ComCoreManager& mgr) {
            m.set_return(mgr.co_add_ref_server_process());
}

void ole32_CoReleaseServerProcess(Marshaler& m, ComCoreManager& mgr) {
            m.set_return(mgr.co_release_server_process());
}

void ole32_CoResumeClassObjects(Marshaler& m, ComCoreManager& mgr) {
            m.set_return(mgr.co_resume_class_objects());
}

void ole32_CoSuspendClassObjects(Marshaler& m, ComCoreManager& mgr) {
            m.set_return(mgr.co_suspend_class_objects());
}

// CoGetCallContext(REFIID, void**). Standard marshaling exposes
// IServerSecurity only while dispatching an incoming COM call.
void ole32_CoGetCallContext(Marshaler& m, ComCoreManager& mgr) {
            m.set_return(mgr.co_get_call_context(m));
}

void ole32_CoGetClassObject(Marshaler& m, ComCoreManager& mgr) {
            m.set_return(mgr.co_get_class_object(m));
}

// CoCreateInstance (5 args, stdcall_bytes=20)
void ole32_CoCreateInstance(Marshaler& m, ComCoreManager& mgr) {
            u32 hr = mgr.co_create_instance(m);
            if ((hr & 0x80000000u) != 0) {
                // One line per (class, interface, HRESULT): a guest that does
                // not check the result dereferences the NULL *ppv later, far
                // from the cause, and the trace gate is often off in exactly
                // the store-launched processes where that happens.
                Guid clsid{}, iid{};
                const bool have_clsid = m.arg_ptr(0) != 0 &&
                    m.read_struct<Guid>(m.arg_ptr(0)).is_ok();
                if (have_clsid) clsid = m.read_struct<Guid>(m.arg_ptr(0)).value();
                if (m.arg_ptr(3) != 0) {
                    if (auto r = m.read_struct<Guid>(m.arg_ptr(3)); r.is_ok()) iid = r.value();
                }
                static std::mutex mutex;
                static std::set<std::string> seen;
                char key[160];
                std::snprintf(key, sizeof(key), "%s %s %08x", format_guid(clsid).c_str(),
                              format_guid(iid).c_str(), hr);
                std::lock_guard lock(mutex);
                if (seen.insert(key).second) {
                    std::fprintf(stderr,
                                 "[ole32] CoCreateInstance clsid=%s iid=%s ctx=0x%x -> 0x%08x "
                                 "(thread in apartment: %s)\n",
                                 format_guid(clsid).c_str(), format_guid(iid).c_str(),
                                 static_cast<u32>(m.arg(2)), hr,
                                 mgr.thread_in_apartment(m) ? "yes" : "no");
                }
            }
            m.set_return(hr);
}

// CoTaskMemAlloc (1 arg, stdcall_bytes=4)
void ole32_CoTaskMemAlloc(Marshaler& m, ComCoreManager& mgr) {
            const u64 size = m.arg(0);
            const GuestAddr addr = mgr.co_task_mem_alloc_guest(size);
            VITREO_TRACE(
                "[ole32] CoTaskMemAlloc(%llu) -> 0x%llx\n",
                static_cast<unsigned long long>(size),
                static_cast<unsigned long long>(addr));
            m.set_return(static_cast<u64>(addr));
}

// CoTaskMemFree (1 arg, stdcall_bytes=4)
void ole32_CoTaskMemFree(Marshaler& m, ComCoreManager& mgr) {
            const GuestAddr address = m.arg_ptr(0);
            VITREO_TRACE(
                "[ole32] CoTaskMemFree(0x%llx)\n",
                static_cast<unsigned long long>(address));
            mgr.co_task_mem_free_guest(address);
}

// CoTaskMemRealloc (2 args, stdcall_bytes=8)
void ole32_CoTaskMemRealloc(Marshaler& m, ComCoreManager& mgr) {
            const GuestAddr address = m.arg_ptr(0);
            const u64 size = m.arg(1);
            m.set_return(mgr.co_task_mem_realloc_guest(address, size));
}

// OleInitialize (1 arg, stdcall_bytes=4)
void ole32_OleInitialize(Marshaler& m, ComCoreManager& mgr) {
            // OleInitialize(NULL) is the only documented call: it enters an
            // STA (so a later CoInitializeEx(MULTITHREADED) is
            // RPC_E_CHANGED_MODE) and takes an init count. pvReserved is
            // reserved and not otherwise interpreted.
            (void)m.arg(0);
            u32 hr = mgr.ole_initialize(m);
            m.set_return(hr);
}

// OleUninitialize (0 args, stdcall_bytes=0)
void ole32_OleUninitialize(Marshaler& m, ComCoreManager& mgr) {
            mgr.ole_uninitialize(m);
}

// CoCreateGuid (1 arg, stdcall_bytes=4)
void ole32_CoCreateGuid(Marshaler& m) {
            const GuestAddr output = m.arg_ptr(0);
            if (output == 0) {
                m.set_return(com::E_INVALIDARG);
                return;
            }
            const auto uuid = generate_uuid_v4();
            if (m.memory().write_bytes(
                    output, uuid.data(), uuid.size()).is_err()) {
                m.set_return(com::E_INVALIDARG);
                return;
            }
            m.set_return(com::S_OK);
}

// -------------------------------------------------------------------------
// CoLoadLibrary / CoFreeLibrary / CoFreeUnusedLibraries
//
// These are LoadLibrary/FreeLibrary plus COM's "unload when unused"
// bookkeeping. Callers pass the returned HINSTANCE to GetProcAddress.
// A missing-export stub returns 0xFFFFFFFF; GetProcAddress on that
// non-module returns NULL, and the caller then calls through it.
// -------------------------------------------------------------------------

// HINSTANCE CoLoadLibrary(LPOLESTR lpszLibName, BOOL bAutoFree)
void ole32_CoLoadLibrary(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.co_load_library(m)); }

// void CoFreeLibrary(HINSTANCE hInst)
void ole32_CoFreeLibrary(Marshaler& m, ComCoreManager& mgr) { mgr.co_free_library(m); m.set_return(0u); }

// void CoFreeUnusedLibraries(void)
//
// Vitreo never marks a library auto-free (CoLoadLibrary's bAutoFree only
// affects unload timing), so there is nothing to release here. Doing
// nothing is what Windows does when no library is eligible.
void ole32_CoFreeUnusedLibraries(Marshaler& m) { m.set_return(0u); }

constexpr ExportRow<ComCoreManager> kComLifecycleExports[] = {
    row<ComCoreManager, ole32_CoInitialize>("CoInitialize", 0, 4),
    row<ComCoreManager, ole32_CoInitializeEx>("CoInitializeEx", 0, 8),
    row<ComCoreManager, ole32_CoUninitialize>("CoUninitialize", 0, 0),
    row<ComCoreManager, ole32_CoIncrementMTAUsage>("CoIncrementMTAUsage", 0, 4),
    row<ComCoreManager, ole32_CoDecrementMTAUsage>("CoDecrementMTAUsage", 0, 4),
    row<ComCoreManager, ole32_CoAddRefServerProcess>("CoAddRefServerProcess", 0, 0),
    row<ComCoreManager, ole32_CoReleaseServerProcess>("CoReleaseServerProcess", 0, 0),
    row<ComCoreManager, ole32_CoResumeClassObjects>("CoResumeClassObjects", 0, 0),
    row<ComCoreManager, ole32_CoSuspendClassObjects>("CoSuspendClassObjects", 0, 0),
    row<ComCoreManager, ole32_CoGetCallContext>("CoGetCallContext", 0, 8),
    row<ComCoreManager, ole32_CoGetClassObject>(
        "CoGetClassObject", 0,
        static_cast<u16>(com_factory_contract::co_get_stdcall_bytes)),
    row<ComCoreManager, ole32_CoCreateInstance>("CoCreateInstance", 0, 20),
};

constexpr ExportRow<ComCoreManager> kComRuntimeExports[] = {
    // CoGetMalloc(DWORD dwMemContext, LPMALLOC* ppMalloc) → HRESULT
    row<ComCoreManager, &ComCoreManager::impl_CoGetMalloc>("CoGetMalloc", 0, 8),
    // CoRegisterInitializeSpy(IInitializeSpy*, ULARGE_INTEGER*) → HRESULT
    row<ComCoreManager, &ComCoreManager::impl_CoRegisterInitializeSpy>(
        "CoRegisterInitializeSpy", 0, 8),
    // CoRevokeInitializeSpy(ULARGE_INTEGER) -- x86 stdcall pops 8 (two dwords).
    row<ComCoreManager, &ComCoreManager::impl_CoRevokeInitializeSpy>(
        "CoRevokeInitializeSpy", 0, 8),
    row<ComCoreManager, &ComCoreManager::imalloc_query_interface>(
        "Vitreo_IMalloc_QueryInterface", 0, 12),
    row<ComCoreManager, &ComCoreManager::imalloc_add_ref>("Vitreo_IMalloc_AddRef", 0, 4),
    row<ComCoreManager, &ComCoreManager::imalloc_release>("Vitreo_IMalloc_Release", 0, 4),
    row<ComCoreManager, &ComCoreManager::imalloc_alloc>("Vitreo_IMalloc_Alloc", 0, 8),
    row<ComCoreManager, &ComCoreManager::imalloc_realloc>("Vitreo_IMalloc_Realloc", 0, 12),
    row<ComCoreManager, &ComCoreManager::imalloc_free>("Vitreo_IMalloc_Free", 0, 8),
    row<ComCoreManager, &ComCoreManager::imalloc_get_size>("Vitreo_IMalloc_GetSize", 0, 8),
    row<ComCoreManager, &ComCoreManager::imalloc_did_alloc>("Vitreo_IMalloc_DidAlloc", 0, 8),
    row<ComCoreManager, &ComCoreManager::imalloc_heap_minimize>(
        "Vitreo_IMalloc_HeapMinimize", 0, 4),
    row<ComCoreManager, ole32_CoTaskMemAlloc>("CoTaskMemAlloc", 0, 4),
    row<ComCoreManager, ole32_CoTaskMemFree>("CoTaskMemFree", 0, 4),
    row<ComCoreManager, ole32_CoTaskMemRealloc>("CoTaskMemRealloc", 0, 8),
    row<ComCoreManager, ole32_OleInitialize>("OleInitialize", 0, 4),
    row<ComCoreManager, ole32_OleUninitialize>("OleUninitialize", 0, 0),
    row<ComCoreManager, ole32_CoCreateGuid>("CoCreateGuid", 0, 4),
    row<ComCoreManager, ole32_CoLoadLibrary>("CoLoadLibrary", 0, 8),
    row<ComCoreManager, ole32_CoFreeLibrary>("CoFreeLibrary", 0, 4),
    row<ComCoreManager, ole32_CoFreeUnusedLibraries>("CoFreeUnusedLibraries", 0, 0),
};

}  // namespace

/// CoInitialize through CoCreateInstance: apartment lifecycle and class
/// creation.
void append_com_lifecycle_thunks(DllExports& exports, ComCoreManager& mgr) {
    append_rows(exports, kComLifecycleExports, mgr);
}

/// CoGetMalloc and the IMalloc vtable, task memory, OLE init, CoCreateGuid
/// and library loading.
void append_com_runtime_thunks(DllExports& exports, ComCoreManager& mgr) {
    append_rows(exports, kComRuntimeExports, mgr);
}

} // namespace vitreo::winapi::ole32
