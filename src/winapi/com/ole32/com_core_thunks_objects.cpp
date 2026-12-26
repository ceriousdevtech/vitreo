// SPDX-License-Identifier: LGPL-2.1-only
/// @file com_core_thunks_objects.cpp
/// @brief ole32 thunks for the internal COM vtable objects: remote proxies,
/// IServerSecurity, ShellLink, IGlobalOptions, FTM/agile/threading-info and
/// memory-stream methods.

#include "shell_item_dialogs.hpp"
#include "com_core.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "com_core_thunks_internal.hpp"
#include "ole_helper_objects.hpp"

#include <atomic>
#include <string>

namespace vitreo::winapi::inline ole32 {

namespace {

// -- Remote proxies and IServerSecurity ---------------------------------------

void ole32_Vitreo_RemoteProxy_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.remote_proxy_query_interface(m));
}
void ole32_Vitreo_RemoteProxy_AddRef(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.remote_proxy_add_ref(m));
}
void ole32_Vitreo_RemoteProxy_Release(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.remote_proxy_release(m));
}
void ole32_Vitreo_RemoteDispatch_GetTypeInfoCount(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.remote_dispatch_get_type_info_count(m));
}
void ole32_Vitreo_RemoteDispatch_GetTypeInfo(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.remote_dispatch_get_type_info(m));
}
void ole32_Vitreo_RemoteDispatch_GetIDsOfNames(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.remote_dispatch_get_ids_of_names(m));
}
void ole32_Vitreo_RemoteDispatch_Invoke(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.remote_dispatch_invoke(m));
}
void ole32_Vitreo_ServerSecurity_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.server_security_query_interface(m));
}
void ole32_Vitreo_ServerSecurity_AddRef(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.server_security_add_ref(m));
}
void ole32_Vitreo_ServerSecurity_Release(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.server_security_release(m));
}
void ole32_Vitreo_ServerSecurity_QueryBlanket(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.server_security_query_blanket(m));
}
void ole32_Vitreo_ServerSecurity_ImpersonateClient(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.server_security_impersonate_client(m));
}
void ole32_Vitreo_ServerSecurity_RevertToSelf(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.server_security_revert_to_self(m));
}
void ole32_Vitreo_ServerSecurity_IsImpersonating(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.server_security_is_impersonating(m));
}

constexpr ExportRow<ComCoreManager> kRemoteProxyExports[] = {
    row<ComCoreManager, ole32_Vitreo_RemoteProxy_QueryInterface>(
        "Vitreo_RemoteProxy_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_RemoteProxy_AddRef>(
        "Vitreo_RemoteProxy_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_RemoteProxy_Release>(
        "Vitreo_RemoteProxy_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_RemoteDispatch_GetTypeInfoCount>(
        "Vitreo_RemoteDispatch_GetTypeInfoCount", 0, 8),
    row<ComCoreManager, ole32_Vitreo_RemoteDispatch_GetTypeInfo>(
        "Vitreo_RemoteDispatch_GetTypeInfo", 0, 16),
    row<ComCoreManager, ole32_Vitreo_RemoteDispatch_GetIDsOfNames>(
        "Vitreo_RemoteDispatch_GetIDsOfNames", 0, 24),
    row<ComCoreManager, ole32_Vitreo_RemoteDispatch_Invoke>(
        "Vitreo_RemoteDispatch_Invoke", 0, 36),
    row<ComCoreManager, ole32_Vitreo_ServerSecurity_QueryInterface>(
        "Vitreo_ServerSecurity_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ServerSecurity_AddRef>(
        "Vitreo_ServerSecurity_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_ServerSecurity_Release>(
        "Vitreo_ServerSecurity_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_ServerSecurity_QueryBlanket>(
        "Vitreo_ServerSecurity_QueryBlanket", 0, 32),
    row<ComCoreManager, ole32_Vitreo_ServerSecurity_ImpersonateClient>(
        "Vitreo_ServerSecurity_ImpersonateClient", 0, 4),
    row<ComCoreManager, ole32_Vitreo_ServerSecurity_RevertToSelf>(
        "Vitreo_ServerSecurity_RevertToSelf", 0, 4),
    row<ComCoreManager, ole32_Vitreo_ServerSecurity_IsImpersonating>(
        "Vitreo_ServerSecurity_IsImpersonating", 0, 4),
};

// -- ShellLink and IGlobalOptions ---------------------------------------------

void ole32_Vitreo_ShellLink_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_query_interface(m));
}
void ole32_Vitreo_ShellLink_AddRef(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_add_ref(m));
}
void ole32_Vitreo_ShellLink_Release(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_release(m));
}
void ole32_Vitreo_GlobalOptions_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.global_options_query_interface(m));
}
void ole32_Vitreo_GlobalOptions_AddRef(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.global_options_add_ref(m));
}
void ole32_Vitreo_GlobalOptions_Release(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.global_options_release(m));
}
void ole32_Vitreo_GlobalOptions_Set(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.global_options_set(m));
}
void ole32_Vitreo_GlobalOptions_Query(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.global_options_query(m));
}

// Internal COM method thunks used by ShellLink vtables
constexpr ExportRow<ComCoreManager> kObjectVtableExports[] = {
    row<ComCoreManager, ole32_Vitreo_ShellLink_QueryInterface>(
        "Vitreo_ShellLink_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ShellLink_AddRef>(
        "Vitreo_ShellLink_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_ShellLink_Release>(
        "Vitreo_ShellLink_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_GlobalOptions_QueryInterface>(
        "Vitreo_GlobalOptions_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_GlobalOptions_AddRef>(
        "Vitreo_GlobalOptions_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_GlobalOptions_Release>(
        "Vitreo_GlobalOptions_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_GlobalOptions_Set>(
        "Vitreo_GlobalOptions_Set", 0, 12),
    row<ComCoreManager, ole32_Vitreo_GlobalOptions_Query>(
        "Vitreo_GlobalOptions_Query", 0, 12),
};

// -- ole32 completions --------------------------------------------------------

// CoAllowSetForegroundWindow: an in-process guest already owns its
// windows, so the permission it transfers is always already held.
void ole32_CoAllowSetForegroundWindow(Marshaler& m) {
    (void)m.arg_ptr(0);
    (void)m.arg_ptr(1);
    m.set_return(com::S_OK);
}
// CoCreateFreeThreadedMarshaler: the free-threaded marshaler exists to let
// an object be used from any apartment without proxying. Vitreo runs every
// apartment in one address space, so the aggregated inner object only has
// to be a valid IUnknown that reports agility; a caller that never
// marshals (the common case) then behaves exactly as on Windows. Callers
// that DO marshal reach IMarshal through QueryInterface, which this inner
// object declines.
void ole32_CoCreateFreeThreadedMarshaler(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.co_create_free_threaded_marshaler(m));
}
// RoGetAgileReference: an agile reference resolves back to the original
// pointer, which is correct when there is no cross-apartment proxying.
void ole32_RoGetAgileReference(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.ro_get_agile_reference(m));
}
// PropVariantCopy: a byte copy is right for every by-value PROPVARIANT
// type; the pointer-bearing ones need their payload duplicated, which
// this refuses rather than aliasing into the source.
void ole32_PropVariantCopy(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.prop_variant_copy(m));
}
// HGLOBAL-backed ILockBytes / IStream accessors. Vitreo's memory streams
// already carry their bytes in guest memory, so the HGLOBAL a caller asks
// for is the stream's own buffer.
void ole32_GetHGlobalFromStream(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.get_hglobal_from_stream(m));
}
void ole32_CreateILockBytesOnHGlobal(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(2);
    if (out != 0) (void)m.write_ptr(out, 0);
    VITREO_TRACE(
        "[ole32] CreateILockBytesOnHGlobal E_NOTIMPL (ILockBytes byte "
        "arrays are not modelled)\n");
    m.set_return(com::E_NOTIMPL);
}
void ole32_GetHGlobalFromILockBytes(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(1);
    if (out != 0) (void)m.write_ptr(out, 0);
    m.set_return(com::E_NOTIMPL);
}
// CoGetObjectContext (2 args, stdcall_bytes=8). Delay-loaded. A missing
// export makes the MSVC delay-load helper raise 0xC06D007F
// (ERROR_PROC_NOT_FOUND) and kill the process.
void ole32_CoGetDefaultContext(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.co_get_default_context(m));
}
void ole32_CoGetCallerTID(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.co_get_caller_tid(m));
}

void ole32_CoGetObjectContext(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.co_get_object_context(m));
}
void ole32_Vitreo_FreeThreadedMarshaler_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.ftm_query_interface(m));
}
void ole32_Vitreo_FreeThreadedMarshaler_AddRef(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.ftm_add_ref(m));
}
void ole32_Vitreo_FreeThreadedMarshaler_Release(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.ftm_release(m));
}
/// The FTM's IMarshal vtable method at @p index (objidl.h IMarshalVtbl order).
template <u32 index>
void ole32_Vitreo_FtmMarshal(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.ftm_marshal_method(m, index));
}
void ole32_Vitreo_AgileReference_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.agile_query_interface(m));
}
void ole32_Vitreo_AgileReference_AddRef(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.agile_add_ref(m));
}
void ole32_Vitreo_AgileReference_Release(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.agile_release(m));
}
void ole32_Vitreo_AgileReference_Resolve(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.agile_resolve(m));
}
// DWORD CoGetCurrentProcess(void) (Learn): a value unique to the calling
// thread that, unlike a thread id, is never reused. Measured
// (cogetcurrentprocess_probe{32,64}.expected): assigned on a thread's
// first call from an increasing counter, the same for every later call
// on that thread, independent of CoInitialize/CoUninitialize. Guest
// threads run on their own host threads.
void ole32_CoGetCurrentProcess(Marshaler& m) {
    static std::atomic<u32> s_next{1};
    thread_local u32 t_value = 0;
    if (t_value == 0) t_value = s_next.fetch_add(1);
    m.set_return(t_value);
}
void ole32_CoGetApartmentType(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.co_get_apartment_type(m));
}
// HRESULT CoGetContextToken(ULONG_PTR* pToken). Called by .NET's COM
// interop; previously an unimplemented-export stub that returned
// 0xFFFFFFFF and never touched the out-parameter.
void ole32_CoGetContextToken(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.co_get_context_token(m));
}
void ole32_Vitreo_ComThreadingInfo_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.com_threading_info_query_interface(m));
}
void ole32_Vitreo_ComThreadingInfo_AddRef(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.com_threading_info_add_ref(m));
}
void ole32_Vitreo_ComThreadingInfo_Release(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.com_threading_info_release(m));
}
void ole32_Vitreo_ComThreadingInfo_GetCurrentApartmentType(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.com_threading_info_get_apartment_type(m));
}
void ole32_Vitreo_ComThreadingInfo_GetCurrentThreadType(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.com_threading_info_get_thread_type(m));
}
void ole32_Vitreo_ComThreadingInfo_GetCurrentLogicalThreadId(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.com_threading_info_get_logical_thread_id(m));
}
void ole32_Vitreo_ComThreadingInfo_SetCurrentLogicalThreadId(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.com_threading_info_set_logical_thread_id(m));
}

constexpr ExportRow<ComCoreManager> kCompletionExports[] = {
    row<ComCoreManager, ole32_CoAllowSetForegroundWindow>(
        "CoAllowSetForegroundWindow", 0, 8),
    row<ComCoreManager, ole32_CoCreateFreeThreadedMarshaler>(
        "CoCreateFreeThreadedMarshaler", 0, 8),
    row<ComCoreManager, ole32_RoGetAgileReference>("RoGetAgileReference", 0, 16),
    row<ComCoreManager, ole32_PropVariantCopy>("PropVariantCopy", 0, 8),
    row<ComCoreManager, ole32_GetHGlobalFromStream>("GetHGlobalFromStream", 0, 8),
    row<ComCoreManager, ole32_CreateILockBytesOnHGlobal>(
        "CreateILockBytesOnHGlobal", 0, 12),
    row<ComCoreManager, ole32_GetHGlobalFromILockBytes>(
        "GetHGlobalFromILockBytes", 0, 8),
    row<ComCoreManager, ole32_CoGetObjectContext>("CoGetObjectContext", 0, 8),
    row<ComCoreManager, ole32_CoGetDefaultContext>("CoGetDefaultContext", 0, 12),
    row<ComCoreManager, ole32_CoGetCallerTID>("CoGetCallerTID", 0, 4),
    row<ComCoreManager, ole32_Vitreo_FreeThreadedMarshaler_QueryInterface>(
        "Vitreo_FreeThreadedMarshaler_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_FreeThreadedMarshaler_AddRef>(
        "Vitreo_FreeThreadedMarshaler_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_FreeThreadedMarshaler_Release>(
        "Vitreo_FreeThreadedMarshaler_Release", 0, 4),
    // The FTM's IMarshal vtable (objidl.h IMarshalVtbl order).
    row<ComCoreManager, ole32_Vitreo_FtmMarshal<0>>(
        "Vitreo_FtmMarshal_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_FtmMarshal<1>>("Vitreo_FtmMarshal_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_FtmMarshal<2>>("Vitreo_FtmMarshal_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_FtmMarshal<3>>(
        "Vitreo_FtmMarshal_GetUnmarshalClass", 0, 28),
    row<ComCoreManager, ole32_Vitreo_FtmMarshal<4>>(
        "Vitreo_FtmMarshal_GetMarshalSizeMax", 0, 28),
    row<ComCoreManager, ole32_Vitreo_FtmMarshal<5>>(
        "Vitreo_FtmMarshal_MarshalInterface", 0, 28),
    row<ComCoreManager, ole32_Vitreo_FtmMarshal<6>>(
        "Vitreo_FtmMarshal_UnmarshalInterface", 0, 16),
    row<ComCoreManager, ole32_Vitreo_FtmMarshal<7>>(
        "Vitreo_FtmMarshal_ReleaseMarshalData", 0, 8),
    row<ComCoreManager, ole32_Vitreo_FtmMarshal<8>>(
        "Vitreo_FtmMarshal_DisconnectObject", 0, 8),
    row<ComCoreManager, ole32_Vitreo_AgileReference_QueryInterface>(
        "Vitreo_AgileReference_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_AgileReference_AddRef>(
        "Vitreo_AgileReference_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AgileReference_Release>(
        "Vitreo_AgileReference_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_AgileReference_Resolve>(
        "Vitreo_AgileReference_Resolve", 0, 12),
    row<ComCoreManager, ole32_CoGetCurrentProcess>("CoGetCurrentProcess", 0, 0),
    row<ComCoreManager, ole32_CoGetApartmentType>("CoGetApartmentType", 0, 8),
    row<ComCoreManager, ole32_CoGetContextToken>("CoGetContextToken", 0, 4),
    row<ComCoreManager, ole32_Vitreo_ComThreadingInfo_QueryInterface>(
        "Vitreo_ComThreadingInfo_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ComThreadingInfo_AddRef>(
        "Vitreo_ComThreadingInfo_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_ComThreadingInfo_Release>(
        "Vitreo_ComThreadingInfo_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_ComThreadingInfo_GetCurrentApartmentType>(
        "Vitreo_ComThreadingInfo_GetCurrentApartmentType", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ComThreadingInfo_GetCurrentThreadType>(
        "Vitreo_ComThreadingInfo_GetCurrentThreadType", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ComThreadingInfo_GetCurrentLogicalThreadId>(
        "Vitreo_ComThreadingInfo_GetCurrentLogicalThreadId", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ComThreadingInfo_SetCurrentLogicalThreadId>(
        "Vitreo_ComThreadingInfo_SetCurrentLogicalThreadId", 0, 8),
};

// -- IShellLink, IPersistFile and IPropertyStore ------------------------------

void ole32_Vitreo_ShellLink_SetPath(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_set_path(m));
}
void ole32_Vitreo_ShellLink_SetArguments(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_set_arguments(m));
}
void ole32_Vitreo_ShellLink_SetWorkingDirectory(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_set_working_directory(m));
}
void ole32_Vitreo_ShellLink_SetDescription(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_set_description(m));
}
void ole32_Vitreo_ShellLink_SetIconLocation(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_set_icon_location(m));
}
void ole32_Vitreo_ShellLink_SetShowCmd(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_set_show_cmd(m));
}
void ole32_Vitreo_ShellLink_GetPath(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_get_path(m));
}
#define VITREO_SHELLLINK_THUNK(name, method) \
    void ole32_Vitreo_ShellLink_##name(Marshaler& m, ComCoreManager& mgr) { m.set_return(mgr.method(m)); }
VITREO_SHELLLINK_THUNK(GetIDList, shelllink_get_idlist)
VITREO_SHELLLINK_THUNK(SetIDList, shelllink_set_idlist)
VITREO_SHELLLINK_THUNK(GetDescription, shelllink_get_description)
VITREO_SHELLLINK_THUNK(GetWorkingDirectory, shelllink_get_working_directory)
VITREO_SHELLLINK_THUNK(GetArguments, shelllink_get_arguments)
VITREO_SHELLLINK_THUNK(GetHotkey, shelllink_get_hotkey)
VITREO_SHELLLINK_THUNK(SetHotkey, shelllink_set_hotkey)
VITREO_SHELLLINK_THUNK(GetShowCmd, shelllink_get_show_cmd)
VITREO_SHELLLINK_THUNK(GetIconLocation, shelllink_get_icon_location)
VITREO_SHELLLINK_THUNK(SetRelativePath, shelllink_set_relative_path)
VITREO_SHELLLINK_THUNK(Resolve, shelllink_resolve)
VITREO_SHELLLINK_THUNK(StreamLoad, shelllink_stream_load)
VITREO_SHELLLINK_THUNK(StreamSave, shelllink_stream_save)
VITREO_SHELLLINK_THUNK(StreamGetSizeMax, shelllink_stream_get_size_max)
#undef VITREO_SHELLLINK_THUNK
void ole32_Vitreo_ShellLink_PersistLoad(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_persist_load(m));
}
void ole32_Vitreo_ShellLink_PersistSave(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_persist_save(m));
}
void ole32_Vitreo_ShellLink_PersistIsDirty(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_persist_is_dirty(m));
}
void ole32_Vitreo_ShellLink_PersistGetClassID(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_persist_get_class_id(m));
}
void ole32_Vitreo_ShellLink_PersistSaveCompleted(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_persist_save_completed(m));
}
void ole32_Vitreo_ShellLink_PersistGetCurFile(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_persist_get_cur_file(m));
}
void ole32_Vitreo_ShellLink_PropGetCount(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_propstore_get_count(m));
}
void ole32_Vitreo_ShellLink_PropGetAt(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_propstore_get_at(m));
}
void ole32_Vitreo_ShellLink_PropGetValue(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_propstore_get_value(m));
}
void ole32_Vitreo_ShellLink_PropSetValue(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_propstore_set_value(m));
}
void ole32_Vitreo_ShellLink_PropCommit(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.shelllink_propstore_commit(m));
}
void ole32_Vitreo_WindowPropertyStore_QueryInterface(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.window_propstore_query_interface(m));
}
void ole32_Vitreo_WindowPropertyStore_AddRef(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.window_propstore_add_ref(m));
}
void ole32_Vitreo_WindowPropertyStore_Release(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.window_propstore_release(m));
}
void ole32_Vitreo_WindowPropertyStore_GetCount(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.window_propstore_get_count(m));
}
void ole32_Vitreo_WindowPropertyStore_GetAt(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.window_propstore_get_at(m));
}
void ole32_Vitreo_WindowPropertyStore_GetValue(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.window_propstore_get_value(m));
}
void ole32_Vitreo_WindowPropertyStore_SetValue(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.window_propstore_set_value(m));
}
void ole32_Vitreo_WindowPropertyStore_Commit(Marshaler& m, ComCoreManager& mgr) {
    m.set_return(mgr.window_propstore_commit(m));
}

constexpr ExportRow<ComCoreManager> kShellLinkExports[] = {
    row<ComCoreManager, ole32_Vitreo_ShellLink_SetPath>("Vitreo_ShellLink_SetPath", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_SetArguments>(
        "Vitreo_ShellLink_SetArguments", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_SetWorkingDirectory>(
        "Vitreo_ShellLink_SetWorkingDirectory", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_SetDescription>(
        "Vitreo_ShellLink_SetDescription", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_SetIconLocation>(
        "Vitreo_ShellLink_SetIconLocation", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ShellLink_SetShowCmd>(
        "Vitreo_ShellLink_SetShowCmd", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_GetPath>("Vitreo_ShellLink_GetPath", 0, 20),
    row<ComCoreManager, ole32_Vitreo_ShellLink_GetIDList>(
        "Vitreo_ShellLink_GetIDList", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_SetIDList>(
        "Vitreo_ShellLink_SetIDList", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_GetDescription>(
        "Vitreo_ShellLink_GetDescription", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ShellLink_GetWorkingDirectory>(
        "Vitreo_ShellLink_GetWorkingDirectory", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ShellLink_GetArguments>(
        "Vitreo_ShellLink_GetArguments", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ShellLink_GetHotkey>(
        "Vitreo_ShellLink_GetHotkey", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_SetHotkey>(
        "Vitreo_ShellLink_SetHotkey", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_GetShowCmd>(
        "Vitreo_ShellLink_GetShowCmd", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_GetIconLocation>(
        "Vitreo_ShellLink_GetIconLocation", 0, 16),
    row<ComCoreManager, ole32_Vitreo_ShellLink_SetRelativePath>(
        "Vitreo_ShellLink_SetRelativePath", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ShellLink_Resolve>("Vitreo_ShellLink_Resolve", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ShellLink_PersistLoad>(
        "Vitreo_ShellLink_PersistLoad", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ShellLink_PersistSave>(
        "Vitreo_ShellLink_PersistSave", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ShellLink_PersistIsDirty>(
        "Vitreo_ShellLink_PersistIsDirty", 0, 4),
    row<ComCoreManager, ole32_Vitreo_ShellLink_PersistGetClassID>(
        "Vitreo_ShellLink_PersistGetClassID", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_PersistSaveCompleted>(
        "Vitreo_ShellLink_PersistSaveCompleted", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_PersistGetCurFile>(
        "Vitreo_ShellLink_PersistGetCurFile", 0, 8),
    // IPersistStream (objidl.h: GetClassID, IsDirty, Load, Save, GetSizeMax);
    // GetClassID and IsDirty are IPersistFile's.
    row<ComCoreManager, ole32_Vitreo_ShellLink_StreamLoad>(
        "Vitreo_ShellLink_StreamLoad", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_StreamSave>(
        "Vitreo_ShellLink_StreamSave", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ShellLink_StreamGetSizeMax>(
        "Vitreo_ShellLink_StreamGetSizeMax", 0, 8),
    // IPropertyStore on CLSID_ShellLink (propsys.h vtable order after
    // IUnknown: GetCount, GetAt, GetValue, SetValue, Commit).
    row<ComCoreManager, ole32_Vitreo_ShellLink_PropGetCount>(
        "Vitreo_ShellLink_PropGetCount", 0, 8),
    row<ComCoreManager, ole32_Vitreo_ShellLink_PropGetAt>(
        "Vitreo_ShellLink_PropGetAt", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ShellLink_PropGetValue>(
        "Vitreo_ShellLink_PropGetValue", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ShellLink_PropSetValue>(
        "Vitreo_ShellLink_PropSetValue", 0, 12),
    row<ComCoreManager, ole32_Vitreo_ShellLink_PropCommit>(
        "Vitreo_ShellLink_PropCommit", 0, 4),
    // SHGetPropertyStoreForWindow's IPropertyStore (IUnknown, then GetCount,
    // GetAt, GetValue, SetValue, Commit).
    row<ComCoreManager, ole32_Vitreo_WindowPropertyStore_QueryInterface>(
        "Vitreo_WindowPropertyStore_QueryInterface", 0, 12),
    row<ComCoreManager, ole32_Vitreo_WindowPropertyStore_AddRef>(
        "Vitreo_WindowPropertyStore_AddRef", 0, 4),
    row<ComCoreManager, ole32_Vitreo_WindowPropertyStore_Release>(
        "Vitreo_WindowPropertyStore_Release", 0, 4),
    row<ComCoreManager, ole32_Vitreo_WindowPropertyStore_GetCount>(
        "Vitreo_WindowPropertyStore_GetCount", 0, 8),
    row<ComCoreManager, ole32_Vitreo_WindowPropertyStore_GetAt>(
        "Vitreo_WindowPropertyStore_GetAt", 0, 12),
    row<ComCoreManager, ole32_Vitreo_WindowPropertyStore_GetValue>(
        "Vitreo_WindowPropertyStore_GetValue", 0, 12),
    row<ComCoreManager, ole32_Vitreo_WindowPropertyStore_SetValue>(
        "Vitreo_WindowPropertyStore_SetValue", 0, 12),
    row<ComCoreManager, ole32_Vitreo_WindowPropertyStore_Commit>(
        "Vitreo_WindowPropertyStore_Commit", 0, 4),
};

// -- SHCreateMemStream IStream ------------------------------------------------

// Internal COM method thunks used by SHCreateMemStream's IStream vtable.
constexpr ExportRow<ComCoreManager> kMemoryStreamExports[] = {
    row<ComCoreManager, &ComCoreManager::memory_stream_query_interface>(
        "Vitreo_MemoryStream_QueryInterface", 0, 12),
    row<ComCoreManager, &ComCoreManager::memory_stream_add_ref>(
        "Vitreo_MemoryStream_AddRef", 0, 4),
    row<ComCoreManager, &ComCoreManager::memory_stream_release>(
        "Vitreo_MemoryStream_Release", 0, 4),
    row<ComCoreManager, &ComCoreManager::memory_stream_read>(
        "Vitreo_MemoryStream_Read", 0, 16),
    row<ComCoreManager, &ComCoreManager::memory_stream_write>(
        "Vitreo_MemoryStream_Write", 0, 16),
    row<ComCoreManager, &ComCoreManager::memory_stream_seek>(
        "Vitreo_MemoryStream_Seek", 0, 20),
    row<ComCoreManager, &ComCoreManager::memory_stream_set_size>(
        "Vitreo_MemoryStream_SetSize", 0, 12),
    row<ComCoreManager, &ComCoreManager::memory_stream_copy_to>(
        "Vitreo_MemoryStream_CopyTo", 0, 24),
    row<ComCoreManager, &ComCoreManager::memory_stream_commit>(
        "Vitreo_MemoryStream_Commit", 0, 8),
    row<ComCoreManager, &ComCoreManager::memory_stream_revert>(
        "Vitreo_MemoryStream_Revert", 0, 4),
    row<ComCoreManager, &ComCoreManager::memory_stream_lock_region>(
        "Vitreo_MemoryStream_LockRegion", 0, 24),
    row<ComCoreManager, &ComCoreManager::memory_stream_unlock_region>(
        "Vitreo_MemoryStream_UnlockRegion", 0, 24),
    row<ComCoreManager, &ComCoreManager::memory_stream_stat>(
        "Vitreo_MemoryStream_Stat", 0, 12),
    row<ComCoreManager, &ComCoreManager::memory_stream_clone>(
        "Vitreo_MemoryStream_Clone", 0, 8),
};

}  // namespace

/// Remote-proxy IUnknown/IDispatch methods, IServerSecurity and the
/// Vitreo_RemoteProxy_Invoke_N slots.
void append_com_remote_proxy_thunks(DllExports& exports, ComCoreManager& mgr) {
    append_rows(exports, kRemoteProxyExports, mgr);
    // Pre-register one gateway for each physical x86 argument count. Runtime
    // proxy vtables use dispatch aliases to select a method while retaining
    // the exact stdcall stack cleanup encoded by its typelib signature.
    for (u16 physical_slots = 1; physical_slots <= 32; ++physical_slots) {
        exports.entries.push_back(ExportEntry{
            "Vitreo_RemoteProxy_Invoke_" + std::to_string(physical_slots),
            0,
            [&mgr](Marshaler& m) {
                m.set_return(mgr.remote_proxy_invoke(m));
            },
            static_cast<u16>(physical_slots * 4u)});
    }
}

/// ShellLink and IGlobalOptions vtable methods.
void append_com_object_vtable_thunks(DllExports& exports, ComCoreManager& mgr) {
    append_rows(exports, kObjectVtableExports, mgr);
    mgr.item_dialogs().append_thunks(exports);
    mgr.helper_objects().append_thunks(exports);
}

/// ole32 completions: FTM, agile references, PROPVARIANT copy, HGLOBAL
/// streams, object context, IComThreadingInfo.
void append_com_completion_thunks(DllExports& exports, ComCoreManager& mgr) {
    append_rows(exports, kCompletionExports, mgr);
}

/// IShellLink and IPersistFile vtable methods.
void append_com_shelllink_thunks(DllExports& exports, ComCoreManager& mgr) {
    append_rows(exports, kShellLinkExports, mgr);
}

/// SHCreateMemStream IStream vtable methods.
void append_com_memory_stream_thunks(DllExports& exports, ComCoreManager& mgr) {
    append_rows(exports, kMemoryStreamExports, mgr);
}

} // namespace vitreo::winapi::ole32
