// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfsrc/mf_source_exports.hpp"

#include "winapi/media/mfplat/mf_export_args.hpp"
#include "winapi/media/mfreadwrite/mfreadwrite_exports.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "winapi/media/mfsrc/mf_source_resolver.hpp"

#include <functional>

namespace vitreo::winapi::inline mfsrc {

using mfx::Args;
using mfx::Builder;

namespace {

constexpr u32 S_OK_ = 0;
constexpr u32 E_POINTER_ = 0x80004003u;
constexpr u32 E_OUTOFMEMORY_ = 0x8007000Eu;
constexpr u32 CLASS_E_CLASSNOTAVAILABLE_ = 0x80040111u;
constexpr u16 VT_VECTOR_LPWSTR = 0x1000 | 31;  // recorded "vt=4127"

/// A VT_VECTOR | VT_LPWSTR PROPVARIANT (CALPWSTR at offset 8: cElems, then
/// pElems at 8 + pointer size); every string and the array CoTaskMemAlloc'd.
u32 write_string_vector(MfRuntime& rt, Marshaler& m, GuestAddr pv, const std::vector<std::u16string>& list) {
    if (pv == 0) return E_POINTER_;  // recorded "MFGetSupportedSchemes(NULL) -> 80004003"
    const u32 ps = m.cpu_is_64bit() ? 8 : 4;
    const GuestAddr arr = rt.task_alloc(std::max<u64>(1, list.size()) * ps);
    if (arr == 0) return E_OUTOFMEMORY_;
    for (usize i = 0; i < list.size(); ++i) {
        const GuestAddr s = rt.task_alloc((list[i].size() + 1) * 2);
        if (s == 0) {
            for (usize k = 0; k < i; ++k) rt.task_free(static_cast<GuestAddr>(m.read_ptr(arr + k * ps).value_or(0)));
            rt.task_free(arr);
            return E_OUTOFMEMORY_;
        }
        for (usize c = 0; c < list[i].size(); ++c) (void)m.write_u16(s + c * 2, static_cast<u16>(list[i][c]));
        (void)m.write_u16(s + list[i].size() * 2, 0);
        (void)m.write_ptr(arr + i * ps, s);
    }
    for (u32 b = 0; b < 8 + 2 * ps; b += 4) (void)m.write_u32(pv + b, 0);
    (void)m.write_u16(pv, VT_VECTOR_LPWSTR);
    (void)m.write_u32(pv + 8, static_cast<u32>(list.size()));
    (void)m.write_ptr(pv + 8 + ps, arr);
    return S_OK_;
}

void add_unique(std::vector<std::u16string>& v, const std::u16string& s) {
    for (const auto& x : v)
        if (x == s) return;
    v.push_back(s);
}

}  // namespace

std::vector<std::u16string> mf_supported_schemes(MfPlatManager& mgr) {
    // Vitreo's only built-in scheme handler is file: (the network schemes
    // Windows lists are not served: decision 11).
    std::vector<std::u16string> out{u"file:"};
    for (const auto& s : mgr.handlers().local_schemes()) add_unique(out, s);
    return out;
}

std::vector<std::u16string> mf_supported_mime_types(MfPlatManager& mgr) {
    // The recorded "== Supported lists" MIME types the built-in handlers
    // parse (video/quicktime and audio/wave are not listed on Windows; the
    // ASF family and audio/L16 have no Vitreo handler).
    std::vector<std::u16string> out{u"video/mp4",  u"audio/mp4",           u"video/x-m4v", u"video/3gpp", u"video/3gpp2",
                                    u"audio/mpeg", u"audio/mp3",           u"audio/aac",   u"audio/aacp", u"audio/vnd.dlna.adts",
                                    u"audio/x-aac", u"audio/wav",          u"audio/x-wav", u"audio/3gpp", u"audio/x-m4a"};
    for (const auto& s : mgr.handlers().local_mime_types()) add_unique(out, s);
    return out;
}

namespace {

constexpr u32 E_NOTIMPL_ = 0x80004001u;
constexpr u32 CLASS_E_NOAGGREGATION_ = 0x80040110u;

/// IClassFactory (unknwn.h: CreateInstance 3, LockServer 4) over a host
/// creator: CreateInstance(pUnkOuter, riid, ppv) refuses aggregation
/// (CLASS_E_NOAGGREGATION, Learn IClassFactory::CreateInstance).
class MfHostClassFactoryObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::ClassFactory;
    using Creator = std::function<u32(Marshaler&, GuestAddr riid, GuestAddr out)>;
    explicit MfHostClassFactoryObject(Creator c) : m_create(std::move(c)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        if (iid == mfsrc::kIidIClassFactory) return MfIface::ClassFactory;
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface, u32 slot, Marshaler& m) override {
        switch (slot) {
            case 3: {
                const GuestAddr outer = m.arg_ptr(1), riid = m.arg_ptr(2), out = m.arg_ptr(3);
                if (out == 0 || riid == 0) return E_POINTER_;
                (void)m.write_ptr(out, 0);
                if (outer != 0) return CLASS_E_NOAGGREGATION_;
                return m_create(m, riid, out);
            }
            case 4: return S_OK_;  // LockServer: the classes live as long as the process
            default: return E_NOTIMPL_;
        }
    }

private:
    Creator m_create;
};

}  // namespace

namespace {

/// The IClassFactory around @p create, queried for @p iid into @p out.
u32 serve_class_factory(MfPlatManager& mgr, Marshaler& m, MfHostClassFactoryObject::Creator create, const MfGuid& iid,
                        GuestAddr out) {
    const GuestAddr cf = mgr.table().create(m, std::make_shared<MfHostClassFactoryObject>(std::move(create)), MfIface::ClassFactory);
    if (!cf) return E_OUTOFMEMORY_;
    const GuestAddr riid = mgr.runtime().task_alloc(16);
    u32 hr = E_OUTOFMEMORY_;
    if (riid) {
        (void)MfAttributeStore::write_guid(m, riid, iid);
        hr = mgr.runtime().query(m, cf, riid, out);
        mgr.runtime().task_free(riid);
    }
    (void)mgr.table().release(m, cf);
    return hr;
}

}  // namespace

u32 mf_host_transform_class_factory(MfPlatManager& mgr, Marshaler& m, const MfGuid& clsid, const MfGuid& iid,
                                    GuestAddr out) {
    if (out == 0) return E_POINTER_;
    (void)m.write_ptr(out, 0);
    auto host = mgr.transforms().host_class(clsid);
    if (!host) return CLASS_E_CLASSNOTAVAILABLE_;
    auto f = *host;
    return serve_class_factory(
        mgr, m,
        [f](Marshaler& wm, GuestAddr riid, GuestAddr pout) {
            MfGuid iid2{};
            (void)MfAttributeStore::read_guid(wm, riid, iid2);
            return f(wm, iid2, pout);
        },
        iid, out);
}

u32 mf_source_class_factory(MfPlatManager& mgr, Marshaler& m, const MfGuid& clsid, const MfGuid& iid, GuestAddr out) {
    if (out == 0) return E_POINTER_;
    (void)m.write_ptr(out, 0);
    MfPlatManager* p = &mgr;
    if (clsid == mfsrc::kClsidMFReadWriteClassFactory) {
        // Recorded "CLSID_MFReadWriteClassFactory InprocServer32: mfreadwrite.dll",
        // "CoCreateInstance(CLSID_MFReadWriteClassFactory) -> 00000000".
        return serve_class_factory(
            mgr, m,
            [p](Marshaler& wm, GuestAddr riid, GuestAddr pout) {
                const GuestAddr f = mf_new_read_write_class_factory(*p, wm);
                if (!f) return E_OUTOFMEMORY_;
                const u32 hr = p->runtime().query(wm, f, riid, pout);
                (void)p->table().release(wm, f);
                return hr;
            },
            iid, out);
    }
    if (clsid == mfsrc::kClsidVideoProcessorMFT || clsid == mfsrc::kClsidCColorConvertDMO ||
        clsid == mfsrc::kClsidCResamplerMediaObject) {
        // Recorded InprocServer32 msvproc.dll / colorcnv.dll / resampledmo.dll:
        // the converters' COM classes, the host implementations behind them.
        return mf_host_transform_class_factory(mgr, m, clsid, iid, out);
    }
    // CLSID_MFSourceResolver, CLSID_MFSourceReader and CLSID_MFSinkWriter are
    // not registered classes (recorded "InprocServer32: absent",
    // "CoGetClassObject(CLSID_MFSourceResolver) -> 80040154").
    return CLASS_E_CLASSNOTAVAILABLE_;
}

DllExports create_mfplat_source_exports(MfPlatManager& mgr) {
    DllExports exports;
    Builder b{exports};
    MfRuntime& rt = mgr.runtime();
    // HRESULT MFCreateSourceResolver(IMFSourceResolver** ppISourceResolver)
    b.hr("MFCreateSourceResolver", "p",
         [&mgr](Marshaler& m, const Args& a) { return MfSourceResolverObject::create(mgr, m, a.p(0)); });
    // HRESULT MFRegisterLocalSchemeHandler(PCWSTR szScheme, IMFActivate* pActivate)
    b.hr("MFRegisterLocalSchemeHandler", "pp",
         [&mgr](Marshaler& m, const Args& a) { return mgr.handlers().register_local_scheme(m, a.p(0), a.p(1)); });
    // HRESULT MFRegisterLocalByteStreamHandler(PCWSTR szFileExtension, PCWSTR szMimeType, IMFActivate* pActivate)
    b.hr("MFRegisterLocalByteStreamHandler", "ppp", [&mgr](Marshaler& m, const Args& a) {
        return mgr.handlers().register_local_byte_stream(m, a.p(0), a.p(1), a.p(2));
    });
    // HRESULT MFGetSupportedSchemes(PROPVARIANT* pPropVarSchemeArray)
    b.hr("MFGetSupportedSchemes", "p",
         [&mgr, &rt](Marshaler& m, const Args& a) { return write_string_vector(rt, m, a.p(0), mf_supported_schemes(mgr)); });
    // HRESULT MFGetSupportedMimeTypes(PROPVARIANT* pPropVarMimeTypeArray)
    b.hr("MFGetSupportedMimeTypes", "p",
         [&mgr, &rt](Marshaler& m, const Args& a) { return write_string_vector(rt, m, a.p(0), mf_supported_mime_types(mgr)); });
    return exports;
}

}  // namespace vitreo::winapi::mfsrc
