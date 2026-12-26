// SPDX-License-Identifier: LGPL-2.1-only
/// @file oleaut32_record_exports.cpp
/// @brief SAFEARRAY descriptor / record-info exports and the ordinal-only
///        imports beside them: #36 SafeArrayAllocDescriptor, #37
///        SafeArrayAllocData, #38 SafeArrayDestroyDescriptor, #41
///        SafeArrayAllocDescriptorEx, #44 SafeArraySetRecordInfo, #45
///        SafeArrayGetRecordInfo, #164 QueryPathOfRegTypeLib, #228
///        VarCyFromDec, #323 GetRecordInfoFromTypeInfo.
///
/// Ordinals: the export table of Windows 11 oleaut32.dll (dumpbin /exports
/// on winoracle), which matches OleAut32.Lib. Behaviour measured by
/// tools/oracle_probe/oleaut32_ordinals_probe.c (.expected, Windows 11 x64):
///  - SafeArrayAllocDescriptorEx: cDims 1..0xFFFF (else E_INVALIDARG, the out
///    pointer untouched), NULL out E_POINTER; vt is not validated. fFeatures
///    is FADF_HAVEIID with the IID before the descriptor for VT_DISPATCH /
///    VT_UNKNOWN, FADF_RECORD (hidden area zero) for VT_RECORD, and
///    FADF_HAVEVARTYPE with the VARTYPE at psa-4 otherwise -- no FADF_BSTR /
///    FADF_VARIANT / FADF_UNKNOWN. cbElements stays 0.
///  - SafeArrayAllocData: cElements x cbElements zeroed bytes, a block even
///    when that is 0; a second call allocates again (the old block is not
///    reused); NULL psa E_INVALIDARG.
///  - SafeArraySetRecordInfo: only an FADF_RECORD array (E_INVALIDARG
///    otherwise and for NULL); the IRecordInfo* lives in the pointer before
///    the descriptor, AddRef'd, the previous one Released; NULL clears it.
///  - VarCyFromDec: scale <= 28 and sign 0 / 0x80 (E_INVALIDARG otherwise),
///    wReserved ignored, value x 10000 rounded half to even,
///    DISP_E_OVERFLOW outside the CY range; *pcyOut untouched on failure.
///  - QueryPathOfRegTypeLib: the registered path for the best version (same
///    major, minor >= requested, highest; 0xFFFF.0xFFFF = the highest of all),
///    LCID falling back to the neutral entry; TYPE_E_LIBNOTREGISTERED with
///    *lpbstrPathName NULL; NULL out E_INVALIDARG.
///  - GetRecordInfoFromTypeInfo: NULL arguments E_INVALIDARG (out untouched);
///    a typeinfo that is not a TKIND_RECORD with a GUID E_INVALIDARG, out NULL.

#include "oleaut32.hpp"
#include "winapi/com/oleaut32/oleaut32_internal2.hpp"
#include "winapi/com/oleaut32/oleaut32_internal.hpp"
#include "winapi/com/oleaut32/oleaut32_safearray_internal.hpp"
#include "winapi/com/oleaut32/typeinfo_layout.generated.hpp"
#include "capsule/registry/registry.hpp"
#include "winapi/common/guid_text.hpp"
#include "winapi/core/marshaler.hpp"

#include <array>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace vitreo::winapi::inline oleaut32 {

namespace {

constexpr u32 kEPointer = 0x80004003u;
constexpr u32 kENotImpl = 0x80004001u;
constexpr u32 kTypeELibNotRegistered = 0x8002801Du;
constexpr u16 kVtUnknown = 13;
constexpr u16 kVtDispatch = 9;
constexpr u16 kVtRecord = 36;
constexpr u32 kTkindRecord = 1;

/// The IRecordInfo* slot of an FADF_RECORD array: the pointer before the
/// descriptor (measured: psa-8 on x64).
GuestAddr record_slot(Marshaler& m, GuestAddr psa) {
    return psa - oleaut_ptr_size(m.cpu_is_64bit());
}

/// Descriptor block for cDims dimensions with the hidden 16 bytes before it.
GuestAddr alloc_descriptor(OleAut32Manager& mgr, Marshaler& m, u32 c_dims) {
    const GuestAddr block = mgr.oa_alloc(
        m, kSaHiddenSize + oleaut_sa_bounds_off(m.cpu_is_64bit()) + c_dims * 8ull);
    if (block == 0) return 0;
    const GuestAddr psa = block + kSaHiddenSize;
    (void)m.write_u16(psa, static_cast<u16>(c_dims));
    return psa;
}

/// HRESULT for a SAFEARRAY** out parameter that may be NULL.
u32 alloc_descriptor_common(OleAut32Manager& mgr, Marshaler& m, u32 c_dims,
                            GuestAddr out, GuestAddr& psa) {
    psa = 0;
    if (out == 0) return kEPointer;
    if (c_dims == 0 || c_dims > 0xFFFFu) return OA_E_INVALIDARG;
    psa = alloc_descriptor(mgr, m, c_dims);
    if (psa == 0) return OA_E_OUTOFMEMORY;
    return S_OK;
}

/// IUnknown-derived vtable slot @p index of @p object.
GuestAddr vtable_slot(Marshaler& m, GuestAddr object, u32 index) {
    const GuestAddr vtbl = static_cast<GuestAddr>(m.read_ptr(object).value_or(0));
    if (vtbl == 0) return 0;
    return static_cast<GuestAddr>(
        m.read_ptr(vtbl + index * oleaut_ptr_size(m.cpu_is_64bit())).value_or(0));
}

} // namespace

// #36 HRESULT SafeArrayAllocDescriptor(UINT cDims, SAFEARRAY** ppsaOut)
void oleaut32::impl_SafeArrayAllocDescriptor(Marshaler& m, OleAut32Manager& mgr) {
    const u32 c_dims = static_cast<u32>(m.arg(0));
    const GuestAddr out = m.arg_ptr(1);
    GuestAddr psa = 0;
    const u32 hr = alloc_descriptor_common(mgr, m, c_dims, out, psa);
    if (hr == S_OK) (void)m.write_ptr(out, psa);  // fFeatures 0 (measured)
    m.set_return(hr);
}

// #41 HRESULT SafeArrayAllocDescriptorEx(VARTYPE vt, UINT cDims,
//                                        SAFEARRAY** ppsaOut)
void oleaut32::impl_SafeArrayAllocDescriptorEx(Marshaler& m, OleAut32Manager& mgr) {
    const u16 vt = static_cast<u16>(m.arg(0));
    const u32 c_dims = static_cast<u32>(m.arg(1));
    const GuestAddr out = m.arg_ptr(2);
    GuestAddr psa = 0;
    const u32 hr = alloc_descriptor_common(mgr, m, c_dims, out, psa);
    if (hr != S_OK) {
        m.set_return(hr);
        return;
    }
    u16 features = FADF_HAVEVARTYPE;
    if (vt == kVtUnknown || vt == kVtDispatch) {
        features = FADF_HAVEIID;
        // IID_IUnknown {00000000-...-C000-000000000046} /
        // IID_IDispatch {00020400-...}.
        const std::array<u8, 16> iid{
            0x00, static_cast<u8>(vt == kVtDispatch ? 0x04 : 0x00),
            static_cast<u8>(vt == kVtDispatch ? 0x02 : 0x00), 0x00,
            0x00, 0x00, 0x00, 0x00, 0xC0, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x46};
        (void)m.memory().write_bytes(psa - 16, iid.data(), iid.size());
    } else if (vt == kVtRecord) {
        features = FADF_RECORD;
    } else {
        (void)m.write_u32(psa - 4, vt);
    }
    (void)m.write_u16(psa + 2, features);
    (void)m.write_ptr(out, psa);
    m.set_return(S_OK);
}

// #37 HRESULT SafeArrayAllocData(SAFEARRAY* psa)
void oleaut32::impl_SafeArrayAllocData(Marshaler& m, OleAut32Manager& mgr) {
    const GuestAddr psa = m.arg_ptr(0);
    SaHeader hdr{};
    if (psa == 0 || !read_sa_header(m, psa, hdr)) {
        m.set_return(OA_E_INVALIDARG);
        return;
    }
    const u64 bytes = sa_total_cells(m, psa, hdr) * hdr.cbElements;
    // The data size is a ULONG on Windows.
    if (bytes > 0xFFFFFFFFull) {
        m.set_return(OA_E_OUTOFMEMORY);
        return;
    }
    const GuestAddr data = mgr.oa_alloc(m, bytes);
    if (data == 0) {
        m.set_return(OA_E_OUTOFMEMORY);
        return;
    }
    (void)m.write_ptr(psa + oleaut_sa_pvdata_off(m.cpu_is_64bit()), data);
    m.set_return(S_OK);
}

// #38 HRESULT SafeArrayDestroyDescriptor(SAFEARRAY* psa)
// Learn: DISP_E_ARRAYISLOCKED for a locked array; the data is not freed.
void oleaut32::impl_SafeArrayDestroyDescriptor(Marshaler& m, OleAut32Manager& mgr) {
    const GuestAddr psa = m.arg_ptr(0);
    if (psa == 0) {
        m.set_return(S_OK);
        return;
    }
    SaHeader hdr{};
    if (!read_sa_header(m, psa, hdr)) {
        m.set_return(OA_E_INVALIDARG);
        return;
    }
    if (hdr.cLocks != 0) {
        m.set_return(DISP_E_ARRAYISLOCKED);
        return;
    }
    if ((hdr.fFeatures & FADF_RECORD) != 0) {
        mgr.com_release(m, static_cast<GuestAddr>(m.read_ptr(record_slot(m, psa)).value_or(0)));
    }
    if ((hdr.fFeatures & (FADF_AUTO | FADF_STATIC | FADF_EMBEDDED)) == 0) {
        mgr.oa_free(psa - kSaHiddenSize);
    }
    m.set_return(S_OK);
}

// #44 HRESULT SafeArraySetRecordInfo(SAFEARRAY* psa, IRecordInfo* prinfo)
void oleaut32::impl_SafeArraySetRecordInfo(Marshaler& m, OleAut32Manager& mgr) {
    const GuestAddr psa = m.arg_ptr(0);
    const GuestAddr info = m.arg_ptr(1);
    SaHeader hdr{};
    if (psa == 0 || !read_sa_header(m, psa, hdr) || (hdr.fFeatures & FADF_RECORD) == 0) {
        m.set_return(OA_E_INVALIDARG);
        return;
    }
    const GuestAddr slot = record_slot(m, psa);
    const GuestAddr old = static_cast<GuestAddr>(m.read_ptr(slot).value_or(0));
    mgr.com_add_ref(m, info);
    (void)m.write_ptr(slot, info);
    mgr.com_release(m, old);
    m.set_return(S_OK);
}

// #45 HRESULT SafeArrayGetRecordInfo(SAFEARRAY* psa, IRecordInfo** prinfo)
void oleaut32::impl_SafeArrayGetRecordInfo(Marshaler& m, OleAut32Manager& mgr) {
    const GuestAddr psa = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    SaHeader hdr{};
    if (psa == 0 || out == 0 || !read_sa_header(m, psa, hdr) ||
        (hdr.fFeatures & FADF_RECORD) == 0) {
        m.set_return(OA_E_INVALIDARG);
        return;
    }
    const GuestAddr info = static_cast<GuestAddr>(m.read_ptr(record_slot(m, psa)).value_or(0));
    mgr.com_add_ref(m, info);
    (void)m.write_ptr(out, info);
    m.set_return(S_OK);
}

// #228 HRESULT VarCyFromDec(const DECIMAL* pdecIn, CY* pcyOut)
u32 var_cy_from_dec(u8 scale, u8 sign, u32 hi32, u64 lo64, i64& out) noexcept {
    if (scale > 28 || (sign != 0 && sign != 0x80)) return OA_E_INVALIDARG;
    using u128 = unsigned __int128;
    const u128 mantissa = (static_cast<u128>(hi32) << 64) | lo64;
    u128 divisor = 1;
    for (u8 i = 0; i < scale; ++i) divisor *= 10;
    const u128 scaled = mantissa * 10000u;  // < 2^110
    u128 q = scaled / divisor;
    const u128 r = scaled % divisor;
    // Round half to even (measured: 123.45675 -> 123.4568, 123.45665 ->
    // 123.4566, 0.00005 -> 0).
    if (r * 2 > divisor || (r * 2 == divisor && (q & 1u) != 0)) ++q;
    constexpr u128 kMaxPositive = static_cast<u128>(INT64_MAX);
    if (sign == 0) {
        if (q > kMaxPositive) return DISP_E_OVERFLOW_HR;
        out = static_cast<i64>(q);
    } else {
        if (q > kMaxPositive + 1) return DISP_E_OVERFLOW_HR;
        out = q == kMaxPositive + 1 ? INT64_MIN : -static_cast<i64>(q);
    }
    return S_OK;
}

void oleaut32::impl_VarCyFromDec(Marshaler& m) {
    const GuestAddr dec = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    const auto scale = m.read_u8(dec + 2);
    const auto sign = m.read_u8(dec + 3);
    const auto hi = m.read_u32(dec + 4);
    const auto lo = m.read_u64(dec + 8);
    if (dec == 0 || out == 0 || !scale || !sign || !hi || !lo) {
        m.set_return(OA_E_INVALIDARG);
        return;
    }
    i64 cy = 0;
    const u32 hr = var_cy_from_dec(scale.value(), sign.value(), hi.value(), lo.value(), cy);
    if (hr == S_OK) (void)m.write_u64(out, static_cast<u64>(cy));
    m.set_return(hr);
}

// #164 HRESULT QueryPathOfRegTypeLib(REFGUID guid, USHORT wMaj, USHORT wMin,
//                                    LCID lcid, LPBSTR lpbstrPathName)
u32 OleAut32Manager::query_path_of_reg_type_lib(Marshaler& m) {
    const GuestAddr guid_ptr = m.arg_ptr(0);
    const u16 major = static_cast<u16>(m.arg(1));
    const u16 minor = static_cast<u16>(m.arg(2));
    const u32 lcid = static_cast<u32>(m.arg(3));
    const GuestAddr out = m.arg_ptr(4);
    if (out == 0 || guid_ptr == 0) return OA_E_INVALIDARG;
    (void)m.write_ptr(out, 0);
    TypeLibGuid libid{};
    if (m.memory().read_bytes(guid_ptr, reinterpret_cast<Byte*>(libid.data()),
                              libid.size()).is_err()) {
        return OA_E_INVALIDARG;
    }
    if (m_registry == nullptr) return kTypeELibNotRegistered;
    const std::string braced = format_guid_braced(libid);
    std::wstring lib_key = L"TypeLib\\";
    for (const char c : braced) lib_key.push_back(static_cast<wchar_t>(c));
    auto lib = m_registry->open_key(capsule::HKEY_CLASSES_ROOT, lib_key, /*create=*/false);
    if (lib.is_err()) return kTypeELibNotRegistered;

    // The version subkeys are "<major>.<minor>" in hex.
    std::optional<std::pair<u32, u32>> best;
    std::wstring best_name;
    if (auto names = m_registry->enum_keys(lib.value()); names.is_ok()) {
        for (const auto& name : names.value()) {
            const auto dot = name.find(L'.');
            if (dot == std::wstring::npos || dot == 0 || dot + 1 >= name.size()) continue;
            u32 vmaj = 0, vmin = 0;
            bool ok = true;
            for (usize i = 0; i < name.size() && ok; ++i) {
                if (i == dot) continue;
                const wchar_t ch = name[i];
                u32 d = 0;
                if (ch >= L'0' && ch <= L'9') d = static_cast<u32>(ch - L'0');
                else if (ch >= L'a' && ch <= L'f') d = static_cast<u32>(ch - L'a' + 10);
                else if (ch >= L'A' && ch <= L'F') d = static_cast<u32>(ch - L'A' + 10);
                else { ok = false; break; }
                u32& v = i < dot ? vmaj : vmin;
                v = (v << 4) | d;
            }
            if (!ok) continue;
            const bool any = major == 0xFFFFu && minor == 0xFFFFu;
            if (!any && (vmaj != major || vmin < minor)) continue;
            const std::pair<u32, u32> v{vmaj, vmin};
            if (!best || v > *best) {
                best = v;
                best_name = name;
            }
        }
    }
    m_registry->close_key(lib.value());
    if (!best) return kTypeELibNotRegistered;

    const std::wstring version_key = lib_key + L"\\" + best_name;
    const bool is64 = m.cpu_is_64bit();
    const auto try_lcid = [&](u32 id, std::wstring& path) {
        wchar_t text[16];
        std::swprintf(text, 16, L"%x", id);
        for (const wchar_t* platform : is64 ? std::array<const wchar_t*, 2>{L"win64", L"win32"}
                                            : std::array<const wchar_t*, 2>{L"win32", L"win64"}) {
            auto key = m_registry->open_key(capsule::HKEY_CLASSES_ROOT,
                                            version_key + L"\\" + text + L"\\" + platform,
                                            /*create=*/false);
            if (key.is_err()) continue;
            auto value = m_registry->query_value(key.value(), L"");
            m_registry->close_key(key.value());
            if (value.is_err()) continue;
            const auto* s = std::get_if<std::wstring>(&value.value().data);
            if (s == nullptr) continue;
            path = *s;
            return true;
        }
        return false;
    };
    std::wstring path;
    const bool found = try_lcid(lcid, path) || try_lcid(lcid & 0x3FFu, path) || try_lcid(0, path);
    if (!found) return kTypeELibNotRegistered;
    // A REG_SZ read keeps its terminator out of the string; strip any the
    // writer stored.
    while (!path.empty() && path.back() == L'\0') path.pop_back();
    std::vector<Byte> utf16(path.size() * 2);
    for (usize i = 0; i < path.size(); ++i) {
        utf16[i * 2] = static_cast<Byte>(path[i] & 0xFF);
        utf16[i * 2 + 1] = static_cast<Byte>((path[i] >> 8) & 0xFF);
    }
    const GuestAddr bstr = allocate_bstr_bytes(m, utf16);
    if (bstr == 0) return OA_E_OUTOFMEMORY;
    (void)m.write_ptr(out, bstr);
    return S_OK;
}

void oleaut32::impl_QueryPathOfRegTypeLib(Marshaler& m, OleAut32Manager& mgr) {
    m.set_return(mgr.query_path_of_reg_type_lib(m));
}

// #323 HRESULT GetRecordInfoFromTypeInfo(ITypeInfo* pTypeInfo,
//                                        IRecordInfo** ppRecInfo)
//
// The typeinfo is read through its own vtable (GetTypeAttr, slot 3;
// ReleaseTypeAttr, slot 19), so any ITypeInfo is checked the same way.
void oleaut32::impl_GetRecordInfoFromTypeInfo(Marshaler& m, OleAut32Manager& mgr) {
    const GuestAddr ti = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    if (ti == 0 || out == 0) {
        m.set_return(OA_E_INVALIDARG);
        return;
    }
    (void)m.write_ptr(out, 0);
    const bool is64 = m.cpu_is_64bit();
    const auto& abi = is64 ? typeinfo_layout::x64 : typeinfo_layout::x86;
    const GuestAddr attr_out = mgr.task_alloc(8);
    if (attr_out == 0) {
        m.set_return(OA_E_OUTOFMEMORY);
        return;
    }
    (void)m.write_ptr(attr_out, 0);
    const u32 hr = static_cast<u32>(
        mgr.call_guest_pointer(m, vtable_slot(m, ti, 3), {ti, attr_out}));
    const GuestAddr attr = static_cast<GuestAddr>(m.read_ptr(attr_out).value_or(0));
    mgr.task_free(attr_out);
    if (hr != S_OK || attr == 0) {
        m.set_return(hr != S_OK ? hr : OA_E_INVALIDARG);
        return;
    }
    std::array<u8, 16> guid{};
    (void)m.memory().read_bytes(attr, guid.data(), guid.size());
    const u32 typekind = m.read_u32(attr + abi.TYPEATTR_typekind).value_or(~0u);
    (void)mgr.call_guest_pointer(m, vtable_slot(m, ti, 19), {ti, attr});
    bool has_guid = false;
    for (const u8 b : guid) has_guid = has_guid || b != 0;
    if (typekind != kTkindRecord || !has_guid) {
        m.set_return(OA_E_INVALIDARG);
        return;
    }
    // A real IRecordInfo walks the record's fields with
    // ITypeInfo::GetVarDesc, which Vitreo's ITypeInfo does not implement yet
    // (TYPE_E_ELEMENTNOTFOUND), so no record info object exists to return.
    static std::once_flag warned;
    std::call_once(warned, [] {
        std::fprintf(stderr,
                     "[vitreo] UNIMPLEMENTED oleaut32!GetRecordInfoFromTypeInfo: "
                     "IRecordInfo over a TKIND_RECORD typeinfo\n");
    });
    m.set_return(kENotImpl);
}

} // namespace vitreo::winapi::oleaut32
