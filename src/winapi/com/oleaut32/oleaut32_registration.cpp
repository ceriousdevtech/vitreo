// SPDX-License-Identifier: LGPL-2.1-only

/// @file oleaut32_registration.cpp
/// @brief Export table for oleaut32's BSTR, VARIANT and SAFEARRAY surface.
///
/// Composition only: maps export names to handlers and records each one's
/// stdcall byte count.
///
/// The handlers it names live in a nested `oleaut32` namespace -- see the internal
/// header -- because their spellings are shared vocabulary across the DLLs in
/// this family.
///
/// Split out of oleaut32.cpp, which was 2,488 lines.
///
/// The export inventory this produces is verified byte-for-byte by
/// tools/architecture/check_export_inventory.sh.
///
/// VITREO_LARGE_FILE_OK: declarative ABI table -- one entry per export. Plan
/// section 4.1 exempts these because length here tracks how many exports
/// Vitreo implements, not how much logic one file carries.

#include "core/cpu/state/cpu_state.hpp"
#include <cmath>
#include "oleaut32.hpp"
#include "oleaut32_date_frame.hpp"
#include "winapi/com/oleaut32/ole_picture.hpp"
#include "winapi/com/oleaut32/oleaut32_internal2.hpp"
#include "winapi/com/oleaut32/oleaut32_internal.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::winapi::inline oleaut32 {

namespace {

// Handlers whose bodies were inline lambdas in create_oleaut32_thunks.

void oleaut32_VariantChangeType(Marshaler& m, OleAut32Manager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0x80070057u /* E_INVALIDARG */); return; }
    impl_VariantChangeType(m, mgr);
}

void oleaut32_RegisterTypeLib(Marshaler& m, OleAut32Manager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0x80070057u /* E_INVALIDARG */); return; }
    impl_RegisterTypeLib(m, mgr);
}

void oleaut32_GetErrorInfo(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.get_error_info(m));
}

void oleaut32_SetErrorInfo(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.set_error_info(m));
}

void oleaut32_CreateErrorInfo(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.create_error_info(m));
}

void oleaut32_DispGetIDsOfNames(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.disp_get_ids_of_names(m));
}

void oleaut32_SafeArrayGetDim(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_get_dim(m));
}

void oleaut32_SafeArrayGetElemsize(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_get_elemsize(m));
}

void oleaut32_SafeArrayGetUBound(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_get_ubound(m));
}

void oleaut32_SafeArrayGetLBound(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_get_lbound(m));
}

void oleaut32_SafeArrayLock(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_lock(m));
}

void oleaut32_SafeArrayUnlock(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_unlock(m));
}

void oleaut32_SafeArrayAccessData(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_access_data(m));
}

void oleaut32_SafeArrayUnaccessData(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_unaccess_data(m));
}

void oleaut32_SafeArrayGetElement(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_get_element(m));
}

void oleaut32_SafeArrayPutElement(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_put_element(m));
}

void oleaut32_SafeArrayCopy(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_copy(m));
}

void oleaut32_SafeArrayPtrOfIndex(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_ptr_of_index(m));
}

void oleaut32_SafeArrayGetVartype(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_get_vartype(m));
}

void oleaut32_DispGetParam(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.disp_get_param(m));
}

void oleaut32_DispCallFunc(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.disp_call_func(m));
}

void oleaut32_DispInvoke(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.disp_invoke(m));
}

void oleaut32_SafeArrayRedim(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.safe_array_redim(m));
}

void oleaut32_VariantTimeToSystemTime(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    u64 bits = 0;
    if (is64 && m.cpu() != nullptr) bits = m.cpu()->sse.xmm[0].u64_[0];
    else bits = (m.arg(0) & 0xFFFFFFFFull) | (m.arg(1) << 32);
    double date = 0;
    std::memcpy(&date, &bits, sizeof(date));
    const GuestAddr out = m.arg_ptr(is64 ? 1 : 2);
    constexpr double kMinDate = -657434.0;
    constexpr double kMaxDate = 2958466.0;
    if (out == 0 || !(date >= kMinDate && date < kMaxDate)) {
        m.set_return(0);
        return;
    }
    double whole = std::trunc(date);
    double fraction = std::fabs(date - whole);
    i64 days = static_cast<i64>(whole);
    i64 seconds = static_cast<i64>(std::llround(fraction * 86400.0));
    if (seconds >= 86400) {
        seconds -= 86400;
        days += (date < 0) ? -1 : 1;
    }
    // Days since 1899-12-30 -> civil date (proleptic Gregorian).
    const i64 z = days + 693899;  // civil_from_days epoch (0000-03-01)
    const i64 era = (z >= 0 ? z : z - 146096) / 146097;
    const i64 doe = z - era * 146097;
    const i64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const i64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const i64 mp = (5 * doy + 2) / 153;
    const i64 day = doy - (153 * mp + 2) / 5 + 1;
    const i64 month = mp < 10 ? mp + 3 : mp - 9;
    const i64 year = yoe + era * 400 + (month <= 2 ? 1 : 0);
    // 1899-12-30 was a Saturday (6).
    const i64 dow = ((days % 7) + 7 + 6) % 7;
    const u16 fields[8] = {
        static_cast<u16>(year), static_cast<u16>(month), static_cast<u16>(dow),
        static_cast<u16>(day), static_cast<u16>(seconds / 3600),
        static_cast<u16>((seconds / 60) % 60), static_cast<u16>(seconds % 60), 0};
    for (u32 i = 0; i < 8; ++i) (void)m.write_u16(out + i * 2, fields[i]);
    m.set_return(1);
}

void oleaut32_LoadTypeLibEx(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.load_type_lib_ex(m));
}

void oleaut32_UnRegisterTypeLib(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.unregister_type_lib(m));
}

void oleaut32_Vitreo_TypeLib_QueryInterface(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typelib_query_interface(m));
}

void oleaut32_Vitreo_TypeLib_AddRef(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typelib_add_ref(m));
}

void oleaut32_Vitreo_TypeLib_Release(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typelib_release(m));
}

void oleaut32_Vitreo_TypeLib_GetTypeInfoCount(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typelib_get_type_info_count(m));
}

void oleaut32_Vitreo_TypeLib_GetTypeInfo(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typelib_get_type_info(m));
}

void oleaut32_Vitreo_TypeLib_GetTypeInfoType(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typelib_get_type_info_type(m));
}

void oleaut32_Vitreo_TypeLib_GetTypeInfoOfGuid(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typelib_get_type_info_of_guid(m));
}

void oleaut32_Vitreo_TypeLib_GetLibAttr(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typelib_get_lib_attr(m));
}

void oleaut32_Vitreo_TypeLib_GetTypeComp(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typelib_get_type_comp(m));
}

void oleaut32_Vitreo_TypeLib_GetDocumentation(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typelib_get_documentation(m));
}

void oleaut32_Vitreo_TypeLib_IsName(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typelib_is_name(m));
}

void oleaut32_Vitreo_TypeLib_FindName(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typelib_find_name(m));
}

void oleaut32_Vitreo_TypeLib_ReleaseTLibAttr(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typelib_release_tlib_attr(m));
}

void oleaut32_Vitreo_TypeInfo_QueryInterface(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_query_interface(m));
}

void oleaut32_Vitreo_TypeInfo_AddRef(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_add_ref(m));
}

void oleaut32_Vitreo_TypeInfo_Release(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_release(m));
}

void oleaut32_Vitreo_TypeInfo_GetTypeAttr(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_get_type_attr(m));
}

void oleaut32_Vitreo_TypeInfo_GetTypeComp(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_get_type_comp(m));
}

void oleaut32_Vitreo_TypeInfo_GetFuncDesc(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_get_func_desc(m));
}

void oleaut32_Vitreo_TypeInfo_GetVarDesc(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_get_var_desc(m));
}

void oleaut32_Vitreo_TypeInfo_GetNames(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_get_names(m));
}

void oleaut32_Vitreo_TypeInfo_GetRefTypeOfImplType(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_get_ref_type_of_impl_type(m));
}

void oleaut32_Vitreo_TypeInfo_GetImplTypeFlags(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_get_impl_type_flags(m));
}

void oleaut32_Vitreo_TypeInfo_GetIDsOfNames(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_get_ids_of_names(m));
}

void oleaut32_Vitreo_TypeInfo_Invoke(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_invoke(m));
}

void oleaut32_Vitreo_TypeInfo_GetDocumentation(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_get_documentation(m));
}

void oleaut32_Vitreo_TypeInfo_GetDllEntry(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_get_dll_entry(m));
}

void oleaut32_Vitreo_TypeInfo_GetRefTypeInfo(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_get_ref_type_info(m));
}

void oleaut32_Vitreo_TypeInfo_AddressOfMember(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_address_of_member(m));
}

void oleaut32_Vitreo_TypeInfo_CreateInstance(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_create_instance(m));
}

void oleaut32_Vitreo_TypeInfo_GetMops(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_get_mops(m));
}

void oleaut32_Vitreo_TypeInfo_GetContainingTypeLib(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_get_containing_type_lib(m));
}

void oleaut32_Vitreo_TypeInfo_ReleaseTypeAttr(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_release_type_attr(m));
}

void oleaut32_Vitreo_TypeInfo_ReleaseFuncDesc(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_release_func_desc(m));
}

void oleaut32_Vitreo_TypeInfo_ReleaseVarDesc(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.typeinfo_release_var_desc(m));
}

// Active objects (active_object.cpp).
void oleaut32_RegisterActiveObject(Marshaler& m, OleAut32Manager& mgr) { m.set_return(mgr.register_active_object(m)); }
void oleaut32_RevokeActiveObject(Marshaler& m, OleAut32Manager& mgr) { m.set_return(mgr.revoke_active_object(m)); }
void oleaut32_GetActiveObject(Marshaler& m, OleAut32Manager& mgr) { m.set_return(mgr.get_active_object(m)); }

// void SetOaNoCache(void) (Learn "SetOaNoCache function", oleauto.h): turns
// off the BSTR cache for the process. Vitreo's BSTR allocator keeps no cache
// (SysFreeString releases each block at once), so allocations already behave
// as they do after this call.
void oleaut32_SetOaNoCache(Marshaler&, OleAut32Manager&) {}

// Every oleaut32 export in registration order (thunk addresses follow it).
constexpr ExportRow<OleAut32Manager> kOleAut32Exports[] = {
    row<OleAut32Manager, impl_SysAllocString>("SysAllocString", 2, 4),
    row<OleAut32Manager, impl_SysAllocStringLen>("SysAllocStringLen", 4, 8),
    row<OleAut32Manager, impl_SysFreeString>("SysFreeString", 6, 4),
    row<OleAut32Manager, impl_SysStringLen>("SysStringLen", 7, 4),
    row<OleAut32Manager, impl_SysStringByteLen>("SysStringByteLen", 149, 4),
    row<OleAut32Manager, impl_VariantInit>("VariantInit", 8, 4),
    row<OleAut32Manager, impl_VariantClear>("VariantClear", 9, 4),
    row<OleAut32Manager, impl_VariantCopy>("VariantCopy", 10, 8),
    // VariantCopyInd (ordinal 11). Non-BYREF variants follow VariantCopy.
    // The export is present at ordinal 11 with an 8-byte stdcall pop.
    // BYREF indirection is not decoded here.
    row<OleAut32Manager, impl_VariantCopy>("VariantCopyInd", 11, 8),
    row<OleAut32Manager, oleaut32_VariantChangeType>("VariantChangeType", 12, 16),
    row<OleAut32Manager, impl_SafeArrayCreate>("SafeArrayCreate", 15, 12),
    row<OleAut32Manager, impl_SafeArrayDestroy>("SafeArrayDestroy", 16, 4),
    // The BSTR block occupies ordinals 2-7: SysAllocString(2),
    // SysReAllocString(3), SysAllocStringLen(4), SysReAllocStringLen(5),
    // SysFreeString(6), SysStringLen(7). The other five are registered above
    // at those ordinals. SysReAllocStringLen must be ordinal 5 as well as a
    // name: an import-by-ordinal that hits a fail-thunk stops the caller.
    row<OleAut32Manager, impl_SysReAllocStringLen>("SysReAllocStringLen", 5, 12),
    // BOOL SysReAllocString(BSTR *pbstr, const OLECHAR *psz)
    //
    // Reallocate to hold the whole of `psz`. Expressed in terms of the length
    // form so both entry points share one allocator and one contract.
    row<OleAut32Manager, impl_SysReAllocString>("SysReAllocString", 3, 8),
    row<OleAut32Manager, impl_LoadTypeLib>("LoadTypeLib", 161, 8),
    row<OleAut32Manager, oleaut32_RegisterTypeLib>("RegisterTypeLib", 163, 12),
    row<OleAut32Manager, impl_OleCreateFontIndirect>("OleCreateFontIndirect", 420, 12),

    // GetErrorInfo (ordinal 200) / SetErrorInfo (ordinal 201): the calling
    // thread's error object (oleaut32_dispatch.cpp).
    row<OleAut32Manager, oleaut32_GetErrorInfo>("GetErrorInfo", 200, 8),
    row<OleAut32Manager, oleaut32_SetErrorInfo>("SetErrorInfo", 201, 8),

    // CreateErrorInfo (ordinal 202) -- HRESULT CreateErrorInfo(ICreateErrorInfo**):
    // the generic error object ole32 implements (oleaut32_dispatch.cpp).
    row<OleAut32Manager, oleaut32_CreateErrorInfo>("CreateErrorInfo", 202, 4),

    // #150 is SysAllocStringByteLen (dumpbin /exports oleaut32.dll on
    // Windows 10); its length is in BYTES, not characters.
    row<OleAut32Manager, impl_SysAllocStringByteLen>("SysAllocStringByteLen", 150, 8),

    // ------------------------------------------------------------------------
    // Export ordinals independently measured from both native system DLLs:
    // tools/oracle_probe/automation_export_ordinals_probe.{x86,x64}.expected.
    // ------------------------------------------------------------------------
    row<OleAut32Manager, oleaut32_SafeArrayGetDim>("SafeArrayGetDim", 17, 4),
    row<OleAut32Manager, oleaut32_SafeArrayGetElemsize>("SafeArrayGetElemsize", 18, 4),
    row<OleAut32Manager, oleaut32_SafeArrayGetUBound>("SafeArrayGetUBound", 19, 12),
    row<OleAut32Manager, oleaut32_SafeArrayGetLBound>("SafeArrayGetLBound", 20, 12),
    row<OleAut32Manager, oleaut32_SafeArrayLock>("SafeArrayLock", 21, 4),
    row<OleAut32Manager, oleaut32_SafeArrayUnlock>("SafeArrayUnlock", 22, 4),
    row<OleAut32Manager, oleaut32_SafeArrayAccessData>("SafeArrayAccessData", 23, 8),
    row<OleAut32Manager, oleaut32_SafeArrayUnaccessData>("SafeArrayUnaccessData", 24, 4),
    row<OleAut32Manager, oleaut32_SafeArrayGetElement>("SafeArrayGetElement", 25, 12),
    row<OleAut32Manager, oleaut32_SafeArrayPutElement>("SafeArrayPutElement", 26, 12),
    row<OleAut32Manager, oleaut32_SafeArrayCopy>("SafeArrayCopy", 27, 8),
    // #148 SafeArrayPtrOfIndex(psa, rgIndices, ppvData). dumpbin: ordinal 148.
    row<OleAut32Manager, oleaut32_SafeArrayPtrOfIndex>("SafeArrayPtrOfIndex", 148, 12),
    row<OleAut32Manager, oleaut32_SafeArrayGetVartype>("SafeArrayGetVartype", 77, 8),

    // #28 DispGetParam -- imported by ordinal.
    row<OleAut32Manager, oleaut32_DispGetParam>("DispGetParam", 28, 20),

    // #146 DispCallFunc and #30 DispInvoke: oleaut32.lib (SDK 10.0.26100.0)
    // and System32/SysWOW64 oleaut32.dll export tables (dumpbin /exports):
    // _DispCallFunc@32 / _DispInvoke@32 on x86.
    row<OleAut32Manager, oleaut32_DispCallFunc>("DispCallFunc", 146, 32),
    row<OleAut32Manager, oleaut32_DispInvoke>("DispInvoke", 30, 32),
    // #29 DispGetIDsOfNames (System32/SysWOW64 oleaut32.dll export tables).
    row<OleAut32Manager, oleaut32_DispGetIDsOfNames>("DispGetIDsOfNames", 29, 16),

    // #40 SafeArrayRedim -- imported by ordinal.
    row<OleAut32Manager, oleaut32_SafeArrayRedim>("SafeArrayRedim", 40, 8),

    // #185 VariantTimeToSystemTime(double, SYSTEMTIME*) -- 12 stdcall bytes.
    // Previously a guessed 16-byte stub at this ordinal.
    // INT VariantTimeToSystemTime(DOUBLE vtime, LPSYSTEMTIME lpSystemTime)
    // https://learn.microsoft.com/en-us/windows/win32/api/oleauto/nf-oleauto-varianttimetosystemtime
    // The DATE is a double: XMM0 on x64 (the pointer is then in RDX, arg 1),
    // two stack slots on x86 (the pointer is arg 2). Measured
    // (tools/oracle_probe/s7_ole_probe.expected): the time rounds to the
    // nearest second with wMilliseconds 0; a negative date's time of day is
    // its |fraction| (-1.25 = 1899-12-29 06:00); the valid range is
    // -657434.0 (100-01-01) .. 2958465.99999 (9999-12-31 23:59:59); out of
    // range is FALSE with the SYSTEMTIME untouched; wDayOfWeek is filled.
    row<OleAut32Manager, oleaut32_VariantTimeToSystemTime>("VariantTimeToSystemTime", 185, 12),

    // ------------------------------------------------------------------------
    // Ordinal-only oleaut32 exports. An unresolved export becomes a
    // fail-thunk returning 0xFFFFFFFF, which deadlocks init on the loader
    // lock. See the implementations above.
    // ------------------------------------------------------------------------
    // #162 LoadRegTypeLib(REFGUID, WORD, WORD, LCID, ITypeLib**)
    row<OleAut32Manager, impl_LoadRegTypeLib>("LoadRegTypeLib", 162, 20),
    // SAFEARRAY descriptors and record info, QueryPathOfRegTypeLib,
    // VarCyFromDec, GetRecordInfoFromTypeInfo (oleaut32_record_exports.cpp).
    // Ordinals: Windows 11 oleaut32.dll's export table (= OleAut32.Lib).
    row<OleAut32Manager, impl_SafeArrayAllocDescriptor>("SafeArrayAllocDescriptor", 36, 8),
    row<OleAut32Manager, impl_SafeArrayAllocData>("SafeArrayAllocData", 37, 4),
    row<OleAut32Manager, impl_SafeArrayDestroyDescriptor>("SafeArrayDestroyDescriptor", 38, 4),
    row<OleAut32Manager, impl_SafeArrayAllocDescriptorEx>("SafeArrayAllocDescriptorEx", 41, 12),
    row<OleAut32Manager, impl_SafeArraySetRecordInfo>("SafeArraySetRecordInfo", 44, 8),
    row<OleAut32Manager, impl_SafeArrayGetRecordInfo>("SafeArrayGetRecordInfo", 45, 8),
    row<OleAut32Manager, impl_QueryPathOfRegTypeLib>("QueryPathOfRegTypeLib", 164, 20),
    row<OleAut32Manager, impl_VarCyFromDec>("VarCyFromDec", 228, 8),
    row<OleAut32Manager, impl_GetRecordInfoFromTypeInfo>("GetRecordInfoFromTypeInfo", 323, 8),
    // #277 VarUI4FromStr(OLECHAR*, LCID, ULONG, ULONG*)
    row<OleAut32Manager, impl_VarUI4FromStr>("VarUI4FromStr", 277, 16),
    // BSTR NDR user-marshal quartet -- ordinals from NT 5.1–10 oleaut32 tables.
    // #283 BSTR_UserSize(ULONG*, ULONG, BSTR*) -> ULONG, 12 stdcall bytes
    row<OleAut32Manager, impl_BSTR_UserSize>("BSTR_UserSize", 283, 12),
    // #284 BSTR_UserMarshal(ULONG*, unsigned char*, BSTR*) -> unsigned char*
    row<OleAut32Manager, impl_BSTR_UserMarshal>("BSTR_UserMarshal", 284, 12),
    // #285 BSTR_UserUnmarshal(ULONG*, unsigned char*, BSTR*) -> unsigned char*
    row<OleAut32Manager, impl_BSTR_UserUnmarshal>("BSTR_UserUnmarshal", 285, 12),
    // #286 BSTR_UserFree(ULONG*, BSTR*) -- void stdcall, 8 bytes on x86.
    row<OleAut32Manager, impl_BSTR_UserFree>("BSTR_UserFree", 286, 8),
    // VARIANT NDR user-marshal quartet (#287–#290).
    row<OleAut32Manager, impl_VARIANT_UserSize>("VARIANT_UserSize", 287, 12),
    row<OleAut32Manager, impl_VARIANT_UserMarshal>("VARIANT_UserMarshal", 288, 12),
    row<OleAut32Manager, impl_VARIANT_UserUnmarshal>("VARIANT_UserUnmarshal", 289, 12),
    row<OleAut32Manager, impl_VARIANT_UserFree>("VARIANT_UserFree", 290, 8),
    // LPSAFEARRAY NDR user-marshal quartet (#291–#294).
    row<OleAut32Manager, impl_LPSAFEARRAY_UserSize>("LPSAFEARRAY_UserSize", 291, 12),
    row<OleAut32Manager, impl_LPSAFEARRAY_UserMarshal>("LPSAFEARRAY_UserMarshal", 292, 12),
    row<OleAut32Manager, impl_LPSAFEARRAY_UserUnmarshal>("LPSAFEARRAY_UserUnmarshal", 293, 12),
    row<OleAut32Manager, impl_LPSAFEARRAY_UserFree>("LPSAFEARRAY_UserFree", 294, 8),
    // #313 VarBstrCat(BSTR, BSTR, LPBSTR) -- stdcall 12 on x86.
    row<OleAut32Manager, impl_VarBstrCat>("VarBstrCat", 313, 12),
    // #314 VarBstrCmp(BSTR, BSTR, LCID, ULONG)
    row<OleAut32Manager, impl_VarBstrCmp>("VarBstrCmp", 314, 16),
    // #411 SafeArrayCreateVector(VARTYPE, LONG, ULONG)
    row<OleAut32Manager, impl_SafeArrayCreateVector>("SafeArrayCreateVector", 411, 12),

    // ------------------------------------------------------------------------
    // Type-library APIs beyond LoadTypeLib/RegisterTypeLib. Ordinals measured
    // on Windows 11 x86 and x64 (automation_export_ordinals_probe.*.expected:
    // LoadTypeLibEx 183, UnRegisterTypeLib 186); importers by ordinal exist
    // (the .NET Framework 4 setup's type-library custom action).
    // ------------------------------------------------------------------------
    row<OleAut32Manager, oleaut32_LoadTypeLibEx>("LoadTypeLibEx", 183, 12),
    row<OleAut32Manager, oleaut32_UnRegisterTypeLib>("UnRegisterTypeLib", 186, 20),

    // ------------------------------------------------------------------------
    // ITypeLib vtable slots for the objects LoadTypeLib hands back. Every slot
    // is filled so a guest can call any of them; the ones Vitreo cannot answer
    // from the library header fail with the documented HRESULT.
    // ------------------------------------------------------------------------
    row<OleAut32Manager, oleaut32_Vitreo_TypeLib_QueryInterface>("Vitreo_TypeLib_QueryInterface", 0, 12),
    row<OleAut32Manager, oleaut32_Vitreo_TypeLib_AddRef>("Vitreo_TypeLib_AddRef", 0, 4),
    row<OleAut32Manager, oleaut32_Vitreo_TypeLib_Release>("Vitreo_TypeLib_Release", 0, 4),
    row<OleAut32Manager, oleaut32_Vitreo_TypeLib_GetTypeInfoCount>("Vitreo_TypeLib_GetTypeInfoCount", 0, 4),
    row<OleAut32Manager, oleaut32_Vitreo_TypeLib_GetTypeInfo>("Vitreo_TypeLib_GetTypeInfo", 0, 12),
    row<OleAut32Manager, oleaut32_Vitreo_TypeLib_GetTypeInfoType>("Vitreo_TypeLib_GetTypeInfoType", 0, 12),
    row<OleAut32Manager, oleaut32_Vitreo_TypeLib_GetTypeInfoOfGuid>("Vitreo_TypeLib_GetTypeInfoOfGuid", 0, 12),
    row<OleAut32Manager, oleaut32_Vitreo_TypeLib_GetLibAttr>("Vitreo_TypeLib_GetLibAttr", 0, 8),
    row<OleAut32Manager, oleaut32_Vitreo_TypeLib_GetTypeComp>("Vitreo_TypeLib_GetTypeComp", 0, 8),
    row<OleAut32Manager, oleaut32_Vitreo_TypeLib_GetDocumentation>("Vitreo_TypeLib_GetDocumentation", 0, 24),
    row<OleAut32Manager, oleaut32_Vitreo_TypeLib_IsName>("Vitreo_TypeLib_IsName", 0, 16),
    row<OleAut32Manager, oleaut32_Vitreo_TypeLib_FindName>("Vitreo_TypeLib_FindName", 0, 24),
    row<OleAut32Manager, oleaut32_Vitreo_TypeLib_ReleaseTLibAttr>("Vitreo_TypeLib_ReleaseTLibAttr", 0, 8),

    // ------------------------------------------------------------------------
    // ITypeInfo vtable slots. Every slot is filled so a guest can call any of
    // them; methods needing decoded FUNCDESC/VARDESC fail.
    // ------------------------------------------------------------------------
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_QueryInterface>("Vitreo_TypeInfo_QueryInterface", 0, 12),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_AddRef>("Vitreo_TypeInfo_AddRef", 0, 4),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_Release>("Vitreo_TypeInfo_Release", 0, 4),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_GetTypeAttr>("Vitreo_TypeInfo_GetTypeAttr", 0, 8),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_GetTypeComp>("Vitreo_TypeInfo_GetTypeComp", 0, 8),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_GetFuncDesc>("Vitreo_TypeInfo_GetFuncDesc", 0, 12),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_GetVarDesc>("Vitreo_TypeInfo_GetVarDesc", 0, 12),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_GetNames>("Vitreo_TypeInfo_GetNames", 0, 20),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_GetRefTypeOfImplType>("Vitreo_TypeInfo_GetRefTypeOfImplType", 0, 12),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_GetImplTypeFlags>("Vitreo_TypeInfo_GetImplTypeFlags", 0, 12),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_GetIDsOfNames>("Vitreo_TypeInfo_GetIDsOfNames", 0, 16),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_Invoke>("Vitreo_TypeInfo_Invoke", 0, 32),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_GetDocumentation>("Vitreo_TypeInfo_GetDocumentation", 0, 24),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_GetDllEntry>("Vitreo_TypeInfo_GetDllEntry", 0, 24),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_GetRefTypeInfo>("Vitreo_TypeInfo_GetRefTypeInfo", 0, 12),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_AddressOfMember>("Vitreo_TypeInfo_AddressOfMember", 0, 16),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_CreateInstance>("Vitreo_TypeInfo_CreateInstance", 0, 16),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_GetMops>("Vitreo_TypeInfo_GetMops", 0, 8),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_GetContainingTypeLib>("Vitreo_TypeInfo_GetContainingTypeLib", 0, 12),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_ReleaseTypeAttr>("Vitreo_TypeInfo_ReleaseTypeAttr", 0, 8),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_ReleaseFuncDesc>("Vitreo_TypeInfo_ReleaseFuncDesc", 0, 8),
    row<OleAut32Manager, oleaut32_Vitreo_TypeInfo_ReleaseVarDesc>("Vitreo_TypeInfo_ReleaseVarDesc", 0, 8),
    row<OleAut32Manager, oleaut32_RegisterActiveObject>("RegisterActiveObject", 33, 16),
    row<OleAut32Manager, oleaut32_RevokeActiveObject>("RevokeActiveObject", 34, 8),
    row<OleAut32Manager, oleaut32_GetActiveObject>("GetActiveObject", 35, 12),
    // automation_export_ordinals_probe.{x86,x64}.expected: ordinal 327.
    row<OleAut32Manager, oleaut32_SetOaNoCache>("SetOaNoCache", 327, 0),
};

}  // namespace

// =============================================================================
// Export Table Factory
// =============================================================================

DllExports create_oleaut32_thunks(OleAut32Manager& mgr) {
    DllExports exports;
    exports.entries.reserve(14);

    append_rows(exports, kOleAut32Exports, mgr);
    // #114 VarBstrFromDate, #184 SystemTimeToVariantTime, #417
    // OleCreatePropertyFrame (oleaut32_date_frame.hpp).
    append_date_frame_exports(exports, mgr);

    // The OLE standard picture and the picture functions (ole_picture.hpp).
    mgr.pictures().add_exports(exports);
    return exports;
}

} // namespace vitreo::winapi::oleaut32
