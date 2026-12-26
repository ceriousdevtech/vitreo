// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfreadwrite/mfreadwrite_exports.hpp"
#include "winapi/core/guest_text.hpp"

#include "winapi/media/mfplat/mf_export_args.hpp"
#include "winapi/media/mfreadwrite/mf_reader_source.hpp"
#include "winapi/media/mfreadwrite/mf_source_reader.hpp"
#include "winapi/media/mfsrc/mf_media_source.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "winapi/media/mfsrc/mf_source_resolver.hpp"

#include <cstdio>
#include <mutex>

namespace vitreo::winapi::inline mfreadwrite {

using mfx::Args;
using mfx::Builder;

namespace {

namespace s = mfsrc;
constexpr u32 E_POINTER_ = 0x80004003u;
constexpr u32 E_INVALIDARG_ = 0x80070057u;
constexpr u32 E_NOTIMPL_ = 0x80004001u;

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

constexpr guest_text::U16zLimits kUrlText{32768, guest_text::OnFault::Truncate, guest_text::OnCap::Truncate};

/// The reader over the media source @p source (one reference the caller
/// keeps). A Vitreo source is driven through its host API; a guest source
/// through its vtable.
u32 reader_over(MfPlatManager& mgr, Marshaler& m, GuestAddr source, GuestAddr attributes, bool owns, GuestAddr& out) {
    out = 0;
    std::shared_ptr<MfReaderSource> rs;
    if (auto host = mgr.table().find_as<MfMediaSourceObject>(source)) {
        rs = HostReaderSource::make(mgr, m, host, source);
    } else {
        u32 hr = 0;
        rs = GuestReaderSource::make(mgr, m, source, hr);
        if (!rs) return hr;
    }
    const u32 hr = MfSourceReaderObject::create(mgr, m, rs, attributes, owns, out);
    if (failed(hr)) rs->detach(m);
    return hr;
}

/// MF_RESOLUTION_MEDIASOURCE | CONTENT_DOES_NOT_HAVE_TO_MATCH_EXTENSION_OR_MIME_TYPE
/// (Learn MFCreateSourceReaderFromURL: the reader uses the source resolver;
/// recorded "MFCreateSourceReaderFromURL(garbage renamed .mp4) -> c00d36c4":
/// content is sniffed past a wrong extension).
constexpr u32 kResolve = s::kMfResolutionMediaSource | s::kMfResolutionContentDoesNotHaveToMatch;

void unimplemented_sink_writer(const char* api) {
    static std::once_flag once;
    std::call_once(once, [api] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfreadwrite!%s: CLSID_MFSinkWriter (no sink writer)\n", api);
    });
}

}  // namespace

u32 mf_source_reader_from_url(MfPlatManager& mgr, Marshaler& m, GuestAddr url, GuestAddr attributes, GuestAddr& out) {
    out = 0;
    if (url == 0) return E_POINTER_;
    MfSourceResolution res(mgr);
    u32 type = s::kMfObjectInvalid;
    GuestAddr obj = 0;
    u32 hr = res.from_url(m, guest_text::read_u16z(m.memory(), url, kUrlText).value_or(u""), kResolve, 0, type, obj);
    if (failed(hr)) return hr;
    hr = reader_over(mgr, m, obj, attributes, true, out);
    (void)mgr.runtime().release(m, obj);
    return hr;
}

u32 mf_source_reader_from_byte_stream(MfPlatManager& mgr, Marshaler& m, GuestAddr byte_stream, GuestAddr attributes,
                                      GuestAddr& out) {
    out = 0;
    if (byte_stream == 0) return E_POINTER_;
    MfSourceResolution res(mgr);
    u32 type = s::kMfObjectInvalid;
    GuestAddr obj = 0;
    u32 hr = res.from_byte_stream(m, byte_stream, nullptr, kResolve, 0, type, obj);
    if (failed(hr)) return hr;
    hr = reader_over(mgr, m, obj, attributes, true, out);
    (void)mgr.runtime().release(m, obj);
    return hr;
}

u32 mf_source_reader_from_media_source(MfPlatManager& mgr, Marshaler& m, GuestAddr source, GuestAddr attributes,
                                       GuestAddr& out) {
    out = 0;
    if (source == 0) return E_POINTER_;
    // The caller's source: not shut down on release when
    // MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN is set (Learn).
    return reader_over(mgr, m, source, attributes, false, out);
}

// ---------------------------------------------------------------- class factory

namespace {

/// IMFReadWriteClassFactory (mfreadwrite.h: CreateInstanceFromURL 3,
/// CreateInstanceFromObject 4).
class MfReadWriteClassFactoryObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::ClassFactory;
    explicit MfReadWriteClassFactoryObject(MfPlatManager& mgr) : m_mgr(mgr) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        if (iid == s::kIidIMFReadWriteClassFactory) return MfIface::ReadWriteClassFactory;
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface, u32 slot, Marshaler& m) override {
        // (clsid, pwszURL | pUnkObject, pAttributes, riid, ppvObject)
        const GuestAddr pclsid = m.arg_ptr(1), what = m.arg_ptr(2), attrs = m.arg_ptr(3), riid = m.arg_ptr(4),
                        out = m.arg_ptr(5);
        if (slot != 3 && slot != 4) return E_NOTIMPL_;
        if (pclsid == 0 || riid == 0 || out == 0) return E_POINTER_;
        (void)m.write_ptr(out, 0);
        MfGuid clsid{};
        (void)MfAttributeStore::read_guid(m, pclsid, clsid);
        if (clsid == s::kClsidMFSinkWriter) {
            unimplemented_sink_writer(slot == 3 ? "IMFReadWriteClassFactory::CreateInstanceFromURL"
                                                : "IMFReadWriteClassFactory::CreateInstanceFromObject");
            return E_NOTIMPL_;
        }
        // Recorded "CreateInstanceFromURL(CLSID_MFSourceResolver) -> 80070057".
        if (!(clsid == s::kClsidMFSourceReader)) return E_INVALIDARG_;
        GuestAddr reader = 0;
        u32 hr;
        if (slot == 3) {
            hr = mf_source_reader_from_url(m_mgr, m, what, attrs, reader);
        } else {
            if (what == 0) return E_POINTER_;
            // A byte stream or a media source; anything else E_INVALIDARG
            // (recorded "CreateInstanceFromObject(CLSID_MFSourceReader,
            // attributes) -> 80070057").
            hr = E_INVALIDARG_;
            for (const MfGuid& iid : {s::kIidIMFByteStream, s::kIidIMFMediaSource}) {
                const GuestAddr q = m_mgr.runtime().task_alloc(24);
                if (!q) return 0x8007000Eu;
                (void)MfAttributeStore::write_guid(m, q, iid);
                (void)m.write_ptr(q + 16, 0);
                const u32 qh = m_mgr.runtime().query(m, what, q, q + 16);
                const GuestAddr itf = static_cast<GuestAddr>(m.read_ptr(q + 16).value_or(0));
                m_mgr.runtime().task_free(q);
                if (failed(qh) || !itf) continue;
                hr = iid == s::kIidIMFByteStream ? mf_source_reader_from_byte_stream(m_mgr, m, itf, attrs, reader)
                                                 : mf_source_reader_from_media_source(m_mgr, m, itf, attrs, reader);
                (void)m_mgr.runtime().release(m, itf);
                break;
            }
        }
        if (failed(hr)) return hr;
        hr = m_mgr.runtime().query(m, reader, riid, out);
        (void)m_mgr.runtime().release(m, reader);
        return hr;
    }

private:
    MfPlatManager& m_mgr;
};

}  // namespace

GuestAddr mf_new_read_write_class_factory(MfPlatManager& mgr, Marshaler& m) {
    return mgr.table().create(m, std::make_shared<MfReadWriteClassFactoryObject>(mgr), MfIface::ReadWriteClassFactory);
}

DllExports create_mfreadwrite_exports(MfPlatManager& mgr) {
    DllExports exports;
    Builder b{exports};
    const auto out_or_null = [](Marshaler& m, GuestAddr pp, u32 hr, GuestAddr reader) {
        // The [out] is NULLed on failure (Learn: *ppSourceReader receives the
        // reader); a NULL out pointer is E_POINTER.
        (void)m.write_ptr(pp, failed(hr) ? 0 : reader);
        return hr;
    };
    // HRESULT MFCreateSourceReaderFromURL(LPCWSTR pwszURL, IMFAttributes* pAttributes, IMFSourceReader** ppSourceReader)
    b.hr("MFCreateSourceReaderFromURL", "ppp", [&mgr, out_or_null](Marshaler& m, const Args& a) {
        if (a.p(2) == 0) return E_POINTER_;
        GuestAddr r = 0;
        return out_or_null(m, a.p(2), mf_source_reader_from_url(mgr, m, a.p(0), a.p(1), r), r);
    });
    // HRESULT MFCreateSourceReaderFromByteStream(IMFByteStream* pByteStream, IMFAttributes* pAttributes, IMFSourceReader** ppSourceReader)
    b.hr("MFCreateSourceReaderFromByteStream", "ppp", [&mgr, out_or_null](Marshaler& m, const Args& a) {
        if (a.p(2) == 0) return E_POINTER_;
        GuestAddr r = 0;
        return out_or_null(m, a.p(2), mf_source_reader_from_byte_stream(mgr, m, a.p(0), a.p(1), r), r);
    });
    // HRESULT MFCreateSourceReaderFromMediaSource(IMFMediaSource* pMediaSource, IMFAttributes* pAttributes, IMFSourceReader** ppSourceReader)
    b.hr("MFCreateSourceReaderFromMediaSource", "ppp", [&mgr, out_or_null](Marshaler& m, const Args& a) {
        if (a.p(2) == 0) return E_POINTER_;
        GuestAddr r = 0;
        return out_or_null(m, a.p(2), mf_source_reader_from_media_source(mgr, m, a.p(0), a.p(1), r), r);
    });
    return exports;
}

}  // namespace vitreo::winapi::mfreadwrite
