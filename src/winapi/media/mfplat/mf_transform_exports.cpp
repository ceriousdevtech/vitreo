// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_transform_exports.hpp"

#include "winapi/media/mfplat/mf_activate.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_export_args.hpp"

namespace vitreo::winapi::inline mfplat {

namespace {

using mfx::Args;
using mfx::Builder;

constexpr u32 E_POINTER_HR = 0x80004003u;

/// A REFGUID / REFCLSID argument: the native code reads through it, so an
/// unreadable pointer faults in the guest (recorded
/// "MFTRegisterLocalByCLSID(NULL clsid): exception c0000005").
bool read_ref_guid(Marshaler& m, GuestAddr p, MfGuid& out) {
    if (MfAttributeStore::read_guid(m, p, out)) return true;
    (void)m.raise_access_violation(false, p);
    return false;
}

} // namespace

DllExports create_mfplat_transform_exports(MfPlatManager& mgr) {
    DllExports exports;
    Builder b{exports};
    MfTransformRegistry& tr = mgr.transforms();
    MfTransformEnum& te = mgr.transform_enum();
    MfPluginControl& pc = mgr.plugin_control();
    MfRuntime& rt = mgr.runtime();

    // HRESULT MFTRegister(CLSID clsidMFT, GUID guidCategory, LPWSTR pszName, UINT32 Flags,
    //     UINT32 cInputTypes, MFT_REGISTER_TYPE_INFO* pInputTypes, UINT32 cOutputTypes,
    //     MFT_REGISTER_TYPE_INFO* pOutputTypes, IMFAttributes* pAttributes)
    b.hr("MFTRegister", "ggpddpdpp", [&tr](Marshaler& m, const Args& a) {
        return tr.register_persistent(m, a.g(0), a.g(1), a.p(2), a.d(3), a.d(4), a.p(5), a.d(6), a.p(7), a.p(8));
    });
    // HRESULT MFTUnregister(CLSID clsidMFT)
    b.hr("MFTUnregister", "g", [&tr](Marshaler& m, const Args& a) { return tr.unregister_persistent(m, a.g(0)); });
    // HRESULT MFTRegisterLocal(IClassFactory*, REFGUID guidCategory, LPCWSTR pszName, UINT32 Flags,
    //     UINT32 cInputTypes, const MFT_REGISTER_TYPE_INFO*, UINT32 cOutputTypes, const MFT_REGISTER_TYPE_INFO*)
    b.hr("MFTRegisterLocal", "pppddpdp", [&tr](Marshaler& m, const Args& a) {
        MfGuid cat;
        if (!read_ref_guid(m, a.p(1), cat)) return E_POINTER_HR;
        return tr.register_local(m, a.p(0), nullptr, cat, a.p(2), a.d(3), a.d(4), a.p(5), a.d(6), a.p(7));
    });
    // HRESULT MFTRegisterLocalByCLSID(REFCLSID clisdMFT, REFGUID guidCategory, LPCWSTR pszName, UINT32 Flags,
    //     UINT32 cInputTypes, const MFT_REGISTER_TYPE_INFO*, UINT32 cOutputTypes, const MFT_REGISTER_TYPE_INFO*)
    b.hr("MFTRegisterLocalByCLSID", "pppddpdp", [&tr](Marshaler& m, const Args& a) {
        MfGuid clsid, cat;
        if (!read_ref_guid(m, a.p(0), clsid) || !read_ref_guid(m, a.p(1), cat)) return E_POINTER_HR;
        return tr.register_local(m, 0, &clsid, cat, a.p(2), a.d(3), a.d(4), a.p(5), a.d(6), a.p(7));
    });
    // HRESULT MFTUnregisterLocal(IClassFactory* pClassFactory)
    b.hr("MFTUnregisterLocal", "p", [&tr](Marshaler& m, const Args& a) { return tr.unregister_local(m, a.p(0)); });
    // HRESULT MFTUnregisterLocalByCLSID(CLSID clsidMFT)
    b.hr("MFTUnregisterLocalByCLSID", "g",
         [&tr](Marshaler& m, const Args& a) { return tr.unregister_local_by_clsid(m, a.g(0)); });
    // HRESULT MFTEnum(GUID guidCategory, UINT32 Flags, MFT_REGISTER_TYPE_INFO* pInputType,
    //     MFT_REGISTER_TYPE_INFO* pOutputType, IMFAttributes* pAttributes, CLSID** ppclsidMFT, UINT32* pcMFTs)
    b.hr("MFTEnum", "gdppppp", [&te](Marshaler& m, const Args& a) {
        return te.enum_clsids(m, a.g(0), a.d(1), a.p(2), a.p(3), a.p(4), a.p(5), a.p(6));
    });
    // HRESULT MFTEnumEx(GUID guidCategory, UINT32 Flags, const MFT_REGISTER_TYPE_INFO* pInputType,
    //     const MFT_REGISTER_TYPE_INFO* pOutputType, IMFActivate*** pppMFTActivate, UINT32* pnumMFTActivate)
    b.hr("MFTEnumEx", "gdpppp", [&te](Marshaler& m, const Args& a) {
        return te.enum_ex(m, a.g(0), a.d(1), a.p(2), a.p(3), a.p(4), a.p(5));
    });
    // HRESULT MFTEnum2(GUID guidCategory, UINT32 Flags, const MFT_REGISTER_TYPE_INFO* pInputType,
    //     const MFT_REGISTER_TYPE_INFO* pOutputType, IMFAttributes* pAttributes,
    //     IMFActivate*** pppMFTActivate, UINT32* pnumMFTActivate)
    b.hr("MFTEnum2", "gdppppp", [&te](Marshaler& m, const Args& a) {
        return te.enum2(m, a.g(0), a.d(1), a.p(2), a.p(3), a.p(4), a.p(5), a.p(6));
    });
    // HRESULT MFTGetInfo(CLSID clsidMFT, LPWSTR* pszName, MFT_REGISTER_TYPE_INFO** ppInputTypes,
    //     UINT32* pcInputTypes, MFT_REGISTER_TYPE_INFO** ppOutputTypes, UINT32* pcOutputTypes,
    //     IMFAttributes** ppAttributes)
    b.hr("MFTGetInfo", "gpppppp", [&tr](Marshaler& m, const Args& a) {
        return tr.get_info(m, a.g(0), a.p(1), a.p(2), a.p(3), a.p(4), a.p(5), a.p(6));
    });
    // HRESULT MFCreateTransformActivate(IMFActivate** ppActivate)
    b.hr("MFCreateTransformActivate", "p", [&tr, &rt](Marshaler& m, const Args& a) {
        return mf_create_transform_activate(m, rt, tr, a.p(0));
    });
    // HRESULT MFGetPluginControl(IMFPluginControl** ppPluginControl)
    b.hr("MFGetPluginControl", "p", [&pc](Marshaler& m, const Args& a) { return pc.get_object(m, a.p(0)); });
    // HRESULT MFGetMFTMerit(IUnknown* pMFT, UINT32 cbVerifier, const BYTE* verifier, DWORD* merit)
    b.hr("MFGetMFTMerit", "pdpp", [&te](Marshaler& m, const Args& a) {
        return te.get_mft_merit(m, a.p(0), a.d(1), a.p(2), a.p(3));
    });
    return exports;
}

} // namespace vitreo::winapi::mfplat
