// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_inventory_exports.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_export_args.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_extension_activate.hpp"
#include "winapi/media/mfplat/mf_media_properties.hpp"
#include "winapi/media/mfplat/mf_mux_stream.hpp"
#include "winapi/media/mfplat/mf_object_buffers.hpp"
#include "winapi/media/mfplat/mf_property_store.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"

#include <array>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdio>

namespace vitreo::winapi::inline mfplat {

namespace {

using mfx::Args;
using mfx::Builder;
using mfx::store_out;

constexpr u32 S_OK_HR = 0;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
// MF_E_NOT_FOUND (mferror.h): recorded
// "MFGetContentProtectionSystemCLSID(PlayReady) -> c00d36d5".
constexpr u32 kNoProtectionSystemHr = 0xC00D36D5u;
constexpr u32 E_FAIL_HR = 0x80004005u;
// HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER): recorded "MFSplitSample(combined, max 1) -> 8007007a".
constexpr u32 kInsufficientBufferHr = 0x8007007Au;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
// Recorded "MFSerializeAttributesToStream(NULL stream) -> c00d36b6"
// (mferror.h MF_E_INVALIDTYPE... is not it; the recording is the source).
constexpr u32 kNullStreamHr = 0xC00D36B6u;
// mfobjects.h MF_ATTRIBUTE_SERIALIZE_OPTIONS.
constexpr u32 MF_ATTRIBUTE_SERIALIZE_UNKNOWN_BYREF = 0x1;
// IStream / ISequentialStream slots (objidl.h).
constexpr u32 kStreamRead = 3, kStreamWrite = 4;

/// The IIDs MFCreateMediaTypeFromProperties asks its argument for, in order
/// (mf_m7_more_probe "MFCreateMediaTypeFromProperties(logging IUnknown) ->
/// 80004002 null qi={b4002af6-...},{5ee3189c-...}").
constexpr MfGuid kPropertiesIid1 = mf_guid(0xb4002af6, 0xacd4, 0x4e5a, 0xa2, 0x4b, 0x5d, 0x74, 0x98, 0xa8, 0xb8, 0xc4);
constexpr MfGuid kPropertiesIid2 = mf_guid(0x5ee3189c, 0x7dbf, 0x5998, 0xad, 0x07, 0x54, 0x14, 0xfb, 0x82, 0x56, 0x7c);

bool hr_failed(u32 hr) { return (hr & 0x80000000u) != 0; }

/// ISequentialStream::Read / Write of @p n bytes through a CoTaskMem
/// staging block. @p done gets the byte count the stream reported.
u32 stream_io(MfRuntime& rt, Marshaler& m, GuestAddr stm, u32 slot, std::vector<u8>& bytes, u32 n, u32& done) {
    done = 0;
    const GuestAddr buf = rt.task_alloc(static_cast<u64>(n) + 4);
    if (buf == 0) return 0x8007000Eu;  // E_OUTOFMEMORY
    const GuestAddr cb = buf + n;
    (void)m.write_u32(cb, 0);
    if (slot == kStreamWrite && n != 0 && m.memory().write_bytes(buf, bytes.data(), n).is_err()) {
        rt.task_free(buf);
        return E_POINTER_HR;
    }
    const u64 args[4] = {stm, buf, n, cb};
    const u32 hr = rt.call(m, stm, slot, args, 4);
    done = std::min(m.read_u32(cb).value_or(0), n);
    if (slot == kStreamRead) {
        bytes.assign(done, 0);
        if (done != 0) (void)m.memory().read_bytes(buf, bytes.data(), done);
    }
    rt.task_free(buf);
    return hr;
}

// MFVIDEOFORMAT (mfobjects.h): videoInfo at 8; SourceChromaSubsampling 24,
// TransferFunction 32, ColorPrimaries 36, TransferMatrix 40, SourceLighting
// 44, NominalRange 56 (the layout mf_media_type_convert.cpp documents).
struct DxvaField {
    u32 format_offset;  ///< MFVIDEOFORMAT byte offset
    u32 shift, bits;    ///< DXVA2_ExtendedFormat bit field (dxva2api.h)
    u32 last;           ///< mfobjects.h enum _Last: values at or above it are not converted
};
// DXVA2_ExtendedFormat: SampleFormat 0-7, VideoChromaSubsampling 8-11,
// NominalRange 12-14, VideoTransferMatrix 15-17, VideoLighting 18-21,
// VideoPrimaries 22-26, VideoTransferFunction 27-31. The _Last values are
// the ones mf_media_type_convert.cpp takes for VIDEOINFOHEADER2's same
// bits; recorded "MFConvertColorInfoFromDXVA(0xFFFFFFFF) -> 00000000
// matrix=7 primaries=0 transfer=0 range=0 siting=0 lighting=0".
constexpr std::array<DxvaField, 6> kDxvaFields{{
    {24, 8, 4, 8},    // chroma siting (MFVideoChromaSubsampling_Last 8)
    {56, 12, 3, 5},   // nominal range (MFNominalRange_Last 5)
    {40, 15, 3, 8},   // transfer matrix (MFVideoTransferMatrix_Last 8)
    {44, 18, 4, 5},   // lighting (MFVideoLighting_Last 5)
    {36, 22, 5, 14},  // primaries (MFVideoPrimaries_Last 14)
    {32, 27, 5, 20},  // transfer function (MFVideoTransFunc_Last 20)
}};

void unimplemented_once(const char* what) {
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat.dll!%s\n", what);
}

/// Reads the REFGUID argument as the native export does: an unreadable
/// pointer faults in the guest.
bool read_guid_ref(Marshaler& m, GuestAddr p, MfGuid& g) {
    auto r = m.read_struct<MfGuid>(p);
    if (r.is_err()) {
        (void)m.raise_access_violation(false, p);
        return false;
    }
    g = r.value();
    return true;
}

}  // namespace

u16 mf_float_to_half(u32 v) {
    const u32 sign = (v & 0x80000000u) >> 16;
    v &= 0x7FFFFFFFu;
    u32 r;
    if (v > 0x47FFEFFFu) {
        r = 0x7FFFu;  // above the largest value: saturate (no infinity)
    } else {
        if (v < 0x38800000u) {
            // A half denormal: shift the implicit-one mantissa into place.
            const u32 shift = 113u - (v >> 23);
            v = shift >= 32 ? 0u : ((0x800000u | (v & 0x7FFFFFu)) >> shift);
        } else {
            v += 0xC8000000u;  // rebias the exponent (127 -> 15)
        }
        r = ((v + 0x0FFFu + ((v >> 13) & 1u)) >> 13) & 0x7FFFu;
    }
    return static_cast<u16>(r | sign);
}

u32 mf_half_to_float(u16 h) {
    u32 mantissa = h & 0x03FFu;
    u32 exponent;
    if ((h & 0x7C00u) != 0) {
        exponent = (h >> 10) & 0x1Fu;
    } else if (mantissa != 0) {
        exponent = 1;
        do {
            --exponent;
            mantissa <<= 1;
        } while ((mantissa & 0x0400u) == 0);
        mantissa &= 0x03FFu;
    } else {
        exponent = static_cast<u32>(-112);
    }
    return (static_cast<u32>(h & 0x8000u) << 16) | ((exponent + 112u) << 23) | (mantissa << 13);
}

namespace {

void register_video_info_and_wrap_exports(Builder& b, MfMediaTypeHelpers& ty) {
    // ---- video media types from DirectShow headers (mfapi.h) -------------------
    // HRESULT MFCreateVideoMediaTypeFromVideoInfoHeader2(const KS_VIDEOINFOHEADER2*,
    //     DWORD cbVideoInfoHeader, QWORD AdditionalVideoFlags, const GUID* pSubtype,
    //     IMFVideoMediaType** ppIVideoMediaType)
    b.hr("MFCreateVideoMediaTypeFromVideoInfoHeader2", "pdqpp", [&ty](Marshaler& m, const Args& a) {
        return ty.create_video_type_from_video_info(m, a.p(0), a.d(1), 0, 0, 0, a.q(2), a.p(3), a.p(4), true);
    });
    // HRESULT MFCreateVideoMediaTypeFromVideoInfoHeader(const KS_VIDEOINFOHEADER*,
    //     DWORD cbVideoInfoHeader, DWORD dwPixelAspectRatioX, DWORD dwPixelAspectRatioY,
    //     MFVideoInterlaceMode InterlaceMode, QWORD VideoFlags, const GUID* pSubtype,
    //     IMFVideoMediaType** ppIVideoMediaType)
    b.hr("MFCreateVideoMediaTypeFromVideoInfoHeader", "pddddqpp", [&ty](Marshaler& m, const Args& a) {
        return ty.create_video_type_from_video_info(m, a.p(0), a.d(1), a.d(2), a.d(3), a.d(4), a.q(5), a.p(6), a.p(7),
                                                    false);
    });

    // ---- wrapped types (Learn MFWrapMediaType / MFUnwrapMediaType) -------------
    // HRESULT MFWrapMediaType(IMFMediaType* pOrig, REFGUID MajorType, REFGUID SubType, IMFMediaType** ppWrap)
    b.hr("MFWrapMediaType", "pppp", [&ty](Marshaler& m, const Args& a) {
        return ty.wrap_media_type(m, a.p(0), a.p(1), a.p(2), a.p(3));
    });
    // HRESULT MFUnwrapMediaType(IMFMediaType* pWrap, IMFMediaType** ppOrig)
    b.hr("MFUnwrapMediaType", "pp", [&ty](Marshaler& m, const Args& a) {
        return ty.unwrap_media_type(m, a.p(0), a.p(1));
    });
}

void register_half_float_and_dxva_exports(Builder& b) {
    // ---- half floats (Learn MFConvertToFP16Array / MFConvertFromFP16Array) ----
    // HRESULT MFConvertToFP16Array(WORD* pDest, const float* pSrc, DWORD dwCount)
    b.hr("MFConvertToFP16Array", "ppd", [](Marshaler& m, const Args& a) {
        const GuestAddr dst = a.p(0), src = a.p(1);
        for (u32 i = 0; i < a.d(2); ++i) {
            auto f = m.read_u32(src + i * 4u);
            if (f.is_err()) {
                (void)m.raise_access_violation(false, src + i * 4u);
                return E_POINTER_HR;
            }
            if (m.write_u16(dst + i * 2u, mf_float_to_half(f.value())).is_err()) {
                (void)m.raise_access_violation(true, dst + i * 2u);
                return E_POINTER_HR;
            }
        }
        return S_OK_HR;  // recorded "MFConvertToFP16Array(count 0) -> 00000000"
    });
    // HRESULT MFConvertFromFP16Array(float* pDest, const WORD* pSrc, DWORD dwCount)
    b.hr("MFConvertFromFP16Array", "ppd", [](Marshaler& m, const Args& a) {
        const GuestAddr dst = a.p(0), src = a.p(1);
        for (u32 i = 0; i < a.d(2); ++i) {
            auto h = m.read_u16(src + i * 2u);
            if (h.is_err()) {
                (void)m.raise_access_violation(false, src + i * 2u);
                return E_POINTER_HR;
            }
            if (m.write_u32(dst + i * 4u, mf_half_to_float(h.value())).is_err()) {
                (void)m.raise_access_violation(true, dst + i * 4u);
                return E_POINTER_HR;
            }
        }
        return S_OK_HR;
    });

    // ---- DXVA colour info (Learn MFConvertColorInfoToDXVA / FromDXVA) ----------
    // HRESULT MFConvertColorInfoToDXVA(DWORD* pdwToDXVA, const MFVIDEOFORMAT* pFromFormat)
    // Recorded "MFConvertColorInfoToDXVA(BT.709 type) -> 00000000 0x288ca5cc"
    // into a DWORD that held 0xCCCCCCCC: the colour fields are written, the
    // SampleFormat bits (0-7) keep the caller's value.
    b.hr("MFConvertColorInfoToDXVA", "pp", [](Marshaler& m, const Args& a) {
        const GuestAddr out = a.p(0), fmt = a.p(1);
        auto cur = m.read_u32(out);
        if (cur.is_err()) {
            (void)m.raise_access_violation(false, out);
            return E_POINTER_HR;
        }
        u32 dx = cur.value();
        for (const auto& f : kDxvaFields) {
            auto v = m.read_u32(fmt + f.format_offset);
            if (v.is_err()) {
                (void)m.raise_access_violation(false, fmt + f.format_offset);
                return E_POINTER_HR;
            }
            const u32 mask = ((1u << f.bits) - 1u) << f.shift;
            dx = (dx & ~mask) | ((v.value() << f.shift) & mask);
        }
        (void)m.write_u32(out, dx);
        return S_OK_HR;
    });
    // HRESULT MFConvertColorInfoFromDXVA(MFVIDEOFORMAT* pToFormat, DWORD dwFromDXVA)
    // Recorded rows "(0)", "(round trip)" and "(0xFFFFFFFF)": each field is
    // written; a field value at or above its enum's _Last becomes 0.
    b.hr("MFConvertColorInfoFromDXVA", "pd", [](Marshaler& m, const Args& a) {
        const GuestAddr fmt = a.p(0);
        const u32 dx = a.d(1);
        for (const auto& f : kDxvaFields) {
            u32 v = (dx >> f.shift) & ((1u << f.bits) - 1u);
            if (v >= f.last) v = 0;
            if (m.write_u32(fmt + f.format_offset, v).is_err()) {
                (void)m.raise_access_violation(true, fmt + f.format_offset);
                return E_POINTER_HR;
            }
        }
        return S_OK_HR;
    });
}

void register_content_protection_exports(Builder& b) {
    // ---- content protection (no protection system on this machine) -----------
    // Recorded on winoracle (no PlayReady hardware path), both bitnesses.
    // HRESULT MFCreateContentProtectionDevice(REFGUID, IMFContentProtectionDevice**)
    b.hr("MFCreateContentProtectionDevice", "pp", [](Marshaler& m, const Args& a) {
        MfGuid sys{};
        if (!read_guid_ref(m, a.p(0), sys)) return E_POINTER_HR;
        // "(PlayReady, NULL) -> 80004003"; "(PlayReady) -> 80004002 out=null".
        if (a.p(1) == 0) return E_POINTER_HR;
        (void)m.write_ptr(a.p(1), 0);
        return E_NOINTERFACE_HR;
    });
    // HRESULT MFIsContentProtectionDeviceSupported(REFGUID, BOOL* isSupported)
    b.hr("MFIsContentProtectionDeviceSupported", "pp", [](Marshaler& m, const Args& a) {
        MfGuid sys{};
        if (!read_guid_ref(m, a.p(0), sys)) return E_POINTER_HR;
        if (a.p(1) == 0) return E_INVALIDARG_HR;  // "(PlayReady, NULL) -> 80070057"
        (void)m.write_u32(a.p(1), 0);             // "-> 00000000 supported=0"
        return S_OK_HR;
    });
    // HRESULT MFGetContentProtectionSystemCLSID(REFGUID, CLSID* pclsid)
    b.hr("MFGetContentProtectionSystemCLSID", "pp", [](Marshaler& m, const Args& a) {
        MfGuid sys{};
        if (!read_guid_ref(m, a.p(0), sys)) return E_POINTER_HR;
        if (a.p(1) == 0) return E_POINTER_HR;  // "(PlayReady, NULL) -> 80004003"
        return kNoProtectionSystemHr;          // "-> c00d36d5 clsid=null"
    });
    // HRESULT MFCreateContentDecryptorContext(REFGUID guidMediaProtectionSystemId,
    //     IMFDXGIDeviceManager* pD3DManager, IMFContentProtectionDevice* pContentProtectionDevice,
    //     IMFContentDecryptorContext** ppContentDecryptorContext)
    b.hr("MFCreateContentDecryptorContext", "pppp", [](Marshaler& m, const Args& a) {
        MfGuid sys{};
        if (!read_guid_ref(m, a.p(0), sys)) return E_POINTER_HR;
        // "(PlayReady, NULL, NULL) -> 80070057", "(GUID_NULL, NULL, NULL) -> 80070057".
        if (a.p(2) == 0 || a.p(3) == 0) return E_INVALIDARG_HR;
        // A device can only come from the application itself (this machine's
        // MFCreateContentProtectionDevice fails); no protection system can
        // serve it.
        unimplemented_once("MFCreateContentDecryptorContext: an application-supplied protection device");
        (void)m.write_ptr(a.p(3), 0);
        return kNoProtectionSystemHr;
    });
}

void register_header_and_property_type_exports(Builder& b, MfPlatManager& mgr, MfMediaTypeHelpers& ty) {
    // ---- DirectShow / bitmap headers (mfapi.h) ---------------------------------
    // HRESULT MFCreateVideoMediaTypeFromBitMapInfoHeader(const BITMAPINFOHEADER*,
    //     DWORD dwPixelAspectRatioX, DWORD dwPixelAspectRatioY, MFVideoInterlaceMode,
    //     QWORD VideoFlags, QWORD qwFramesPerSecondNumerator, QWORD
    //     qwFramesPerSecondDenominator, DWORD dwMaxBitRate, IMFVideoMediaType**)
    // Recorded E_FAIL for every input, NULL header and NULL out included
    // ("BitMapInfoHeader RGB32 176x144 -> 80004005 null", "Bmih NULL header /
    // NULL out -> 80004005"): Windows serves only the Ex form.
    b.hr("MFCreateVideoMediaTypeFromBitMapInfoHeader", "pdddqqqdp", [](Marshaler&, const Args&) { return E_FAIL_HR; });
    // HRESULT MFCreateVideoMediaTypeFromBitMapInfoHeaderEx(const BITMAPINFOHEADER*,
    //     UINT32 cbBitMapInfoHeader, DWORD dwPixelAspectRatioX, DWORD dwPixelAspectRatioY,
    //     MFVideoInterlaceMode, QWORD VideoFlags, DWORD dwFramesPerSecondNumerator,
    //     DWORD dwFramesPerSecondDenominator, DWORD dwMaxBitRate, IMFVideoMediaType**)
    b.hr("MFCreateVideoMediaTypeFromBitMapInfoHeaderEx", "pddddqdddp", [&ty](Marshaler& m, const Args& a) {
        mfconv::BitmapTypeArgs t;
        t.par_x = a.d(2);
        t.par_y = a.d(3);
        t.interlace = a.d(4);
        t.flags = a.q(5);
        t.fps_n = a.d(6);
        t.fps_d = a.d(7);
        t.max_bitrate = a.d(8);
        return ty.create_video_type_from_bitmap_info(m, a.p(0), a.d(1), t, a.p(9));
    });
    // HRESULT MFCreateMediaTypeFromRepresentation(GUID guidRepresentation,
    //     LPVOID pvRepresentation, IMFMediaType** ppIMediaType)
    b.hr("MFCreateMediaTypeFromRepresentation", "gpp", [&ty](Marshaler& m, const Args& a) {
        return ty.create_from_representation(m, a.g(0), a.p(1), a.p(2));
    });
    // HRESULT MFValidateMediaTypeSize(GUID FormatType, UINT8* pBlock, UINT32 cbSize)
    b.hr("MFValidateMediaTypeSize", "gpd", [](Marshaler& m, const Args& a) {
        const MfGuid fmt = a.g(0);
        const GuestAddr blk = a.p(1);
        const u32 cb = a.d(2);
        std::vector<u8> bytes(cb);
        if (blk != 0 && cb != 0 && m.memory().read_bytes(blk, bytes.data(), cb).is_err()) {
            (void)m.raise_access_violation(false, blk);
            return E_POINTER_HR;
        }
        // The validator reads fixed offsets of the structure: give it room.
        bytes.resize(std::max<usize>(cb, 256), 0);
        return mfconv::validate_format_block(fmt, blk ? bytes.data() : nullptr, cb);
    });

    // ---- media type from WinRT properties (mfapi.h) -----------------------------
    // HRESULT MFCreateMediaTypeFromProperties(IUnknown* punkStream, IMFMediaType** ppMediaType)
    // The argument is asked for two interfaces in order (recorded); an
    // object without either is E_NOINTERFACE with *ppMediaType NULL
    // ("(empty store) / (IMFAttributes) -> 80004002 null").
    b.hr("MFCreateMediaTypeFromProperties", "pp", [&mgr](Marshaler& m, const Args& a) {
        if (a.p(0) == 0 || a.p(1) == 0) return E_POINTER_HR;  // "(NULL)", "(store, NULL) -> 80004003"
        (void)m.write_ptr(a.p(1), 0);
        MfRuntime& rt = mgr.runtime();
        const GuestAddr iid = rt.task_alloc(16 + 8);
        if (iid == 0) return 0x8007000Eu;
        for (const MfGuid& g : {kPropertiesIid1, kPropertiesIid2}) {
            (void)MfAttributeStore::write_guid(m, iid, g);
            (void)m.write_ptr(iid + 16, 0);
            if (hr_failed(rt.query(m, a.p(0), iid, iid + 16))) continue;
            GuestAddr map = static_cast<GuestAddr>(m.read_ptr(iid + 16).value_or(0));
            if (g == kPropertiesIid1 && map != 0) {
                // IMediaEncodingProperties::get_Properties (slot 6): its IMap.
                const GuestAddr props = map;
                (void)m.write_ptr(iid + 16, 0);
                const u64 args[2] = {props, iid + 16};
                const u32 hr = rt.call(m, props, 6, args, 2);
                (void)rt.release(m, props);
                map = static_cast<GuestAddr>(m.read_ptr(iid + 16).value_or(0));
                if (hr_failed(hr) || map == 0) {
                    rt.task_free(iid);
                    return hr_failed(hr) ? hr : E_POINTER_HR;
                }
            }
            rt.task_free(iid);
            if (map == 0) return E_NOINTERFACE_HR;
            // "rev the map itself ... -> 00000000 set": the IMap alone works too.
            return mf_media_type_from_property_map(mgr, m, map, a.p(1));
        }
        rt.task_free(iid);
        return E_NOINTERFACE_HR;
    });
}

void register_attribute_stream_exports(Builder& b, MfPlatManager& mgr) {
    // ---- attribute streams (mfobjects.h) ----------------------------------------
    // Recorded format (mf_m7_more_probe "ser 3 items bytes=117: ..."): u32
    // blob size, then the MFGetAttributesAsBlob blob; with
    // MF_ATTRIBUTE_SERIALIZE_UNKNOWN_BYREF a u32 count of IUnknown items
    // follows, each {GUID key, u32 size, a marshalled interface}.
    // HRESULT MFSerializeAttributesToStream(IMFAttributes*, DWORD dwOptions, IStream*)
    b.hr("MFSerializeAttributesToStream", "pdp", [&mgr](Marshaler& m, const Args& a) {
        if (a.p(0) == 0) {
            (void)m.raise_access_violation(false, 0);  // "ser NULL attributes: exception c0000005"
            return E_POINTER_HR;
        }
        MfRuntime& rt = mgr.runtime();
        u32 hr = S_OK_HR;
        auto items = MfAttributeStore::read_any(rt, m, a.p(0), hr);
        if (!items) return hr;
        if (a.p(2) == 0) return kNullStreamHr;  // "(NULL stream) -> c00d36b6"
        const bool byref = (a.d(1) & MF_ATTRIBUTE_SERIALIZE_UNKNOWN_BYREF) != 0;
        u32 unknowns = 0;
        for (const auto& it : *items) unknowns += it.vt == kVtUnknown ? 1u : 0u;
        if (byref && unknowns != 0) {
            // Each IUnknown is written as CoMarshalInterface output ("ser
            // IUnknown BYREF": an OBJREF of 68 bytes); Vitreo's ole32 has no
            // CoMarshalInterface yet.
            unimplemented_once("MFSerializeAttributesToStream: UNKNOWN_BYREF with IUnknown items");
            return E_NOTIMPL_HR;
        }
        MfAttributeStore st(rt);
        st.assign_in_order(m, *items);  // the items as the store lists them
        std::vector<u8> blob = st.to_blob_bytes();
        st.clear(m);
        std::vector<u8> out(4);
        const u32 size = static_cast<u32>(blob.size());
        std::memcpy(out.data(), &size, 4);
        out.insert(out.end(), blob.begin(), blob.end());
        if (byref) out.insert(out.end(), 4, 0);  // "ser BYREF no IUnknown bytes=121: ... 00 00 00 00"
        u32 done = 0;
        hr = stream_io(rt, m, a.p(2), kStreamWrite, out, static_cast<u32>(out.size()), done);
        return hr_failed(hr) ? hr : S_OK_HR;
    });
    // HRESULT MFDeserializeAttributesFromStream(IMFAttributes*, DWORD dwOptions, IStream*)
    b.hr("MFDeserializeAttributesFromStream", "pdp", [&mgr](Marshaler& m, const Args& a) {
        if (a.p(2) == 0) {
            (void)m.raise_access_violation(false, 0);  // the stream is called through its vtable
            return E_POINTER_HR;
        }
        MfRuntime& rt = mgr.runtime();
        std::vector<u8> head;
        u32 got = 0;
        u32 hr = stream_io(rt, m, a.p(2), kStreamRead, head, 4, got);
        if (hr_failed(hr)) return hr;
        // "des 3 bytes", "des prefix 0", "des prefix 64 of 8" (the stream is
        // read to its end) and "(empty stream)": E_INVALIDARG, items kept.
        if (got < 4) return E_INVALIDARG_HR;
        u32 size = 0;
        std::memcpy(&size, head.data(), 4);
        std::vector<u8> blob;
        hr = stream_io(rt, m, a.p(2), kStreamRead, blob, size, got);
        if (hr_failed(hr)) return hr;
        if (got < size) return E_INVALIDARG_HR;
        auto parsed = MfAttributeStore::parse_blob(blob);
        if (!parsed) return E_INVALIDARG_HR;
        // Every prior item is gone ("des at 5 count 3": the 99 is replaced).
        if (auto own = mgr.table().find_as<MfAttributeObject>(a.p(0))) {
            hr = own->attrs.from_blob_bytes(m, blob);
        } else {
            MfAttributeStore st(rt);
            hr = st.from_blob_bytes(m, blob);
            if (!hr_failed(hr)) hr = st.copy_to(m, a.p(0));
            st.clear(m);
        }
        if (hr_failed(hr)) return hr;
        if ((a.d(1) & MF_ATTRIBUTE_SERIALIZE_UNKNOWN_BYREF) == 0) return S_OK_HR;  // "without BYREF pos=117"
        hr = stream_io(rt, m, a.p(2), kStreamRead, head, 4, got);
        if (hr_failed(hr)) return hr;
        if (got < 4) return E_INVALIDARG_HR;  // "des plain with BYREF -> 80070057", items set
        u32 count = 0;
        std::memcpy(&count, head.data(), 4);
        if (count == 0) return S_OK_HR;  // "des BYREF no IUnknown pos=121"
        unimplemented_once("MFDeserializeAttributesFromStream: UNKNOWN_BYREF interfaces");
        return E_NOTIMPL_HR;
    });
}

void register_buffer_and_object_exports(Builder& b, MfPlatManager& mgr) {
    // ---- D3D12 synchronization (mfd3d12.h) ---------------------------------------
    // HRESULT MFCreateD3D12SynchronizationObject(ID3D12Device* pDevice, REFIID riid, void** ppvSyncObject)
    b.hr("MFCreateD3D12SynchronizationObject", "ppp", [](Marshaler& m, const Args& a) {
        if (a.p(0) == 0) {
            // "(NULL device) -> 80070057", "(NULL device) out=null".
            if (a.p(2) != 0) (void)m.write_ptr(a.p(2), 0);
            return E_INVALIDARG_HR;
        }
        // IMFD3D12SynchronizationObject(Commands) over a real ID3D12Device
        // needs D3D12 fences; Vitreo's D3D12 is not on this branch.
        unimplemented_once("MFCreateD3D12SynchronizationObject: a D3D12 device");
        if (a.p(2) != 0) (void)m.write_ptr(a.p(2), 0);
        return E_NOTIMPL_HR;
    });

    // ---- cross-adapter buffer (mfapi.h NTDDI_WIN10_RS4) ---------------------------
    // HRESULT MFCreateDXGICrossAdapterBuffer(REFIID riid, IUnknown* punkSurface,
    //     UINT uSubresourceIndex, BOOL fBottomUpWhenLinear, IMFMediaBuffer** ppBuffer)
    // winoracle-gpu (mf_m7_inventory_b_probe "cross ..."): every D3D11 texture
    // (BGRA, NV12, arrays, SHARED / SHARED_NTHANDLE / KEYEDMUTEX, STAGING),
    // a non-texture object and NULL answer E_POINTER with *ppBuffer NULL,
    // whatever riid; a subresource other than 0 E_INVALIDARG (also slice 1
    // of an array): the buffer is over a Direct3D 12 cross-adapter resource.
    b.hr("MFCreateDXGICrossAdapterBuffer", "ppddp", [&mgr](Marshaler& m, const Args& a) {
        if (a.p(4) != 0) (void)m.write_ptr(a.p(4), 0);
        if (a.d(2) != 0) return E_INVALIDARG_HR;  // "sub=9 -> 80070057", "array 3 sub=1 ... -> 80070057"
        MfRuntime& rt = mgr.runtime();
        bool d3d12 = false;
        if (a.p(1) != 0) {
            const GuestAddr sc = rt.task_alloc(24);
            if (sc == 0) return 0x8007000Eu;
            // d3d12.h IID_ID3D12Resource {696442be-a72e-4059-bc79-5b5c98040fad}.
            (void)MfAttributeStore::write_guid(m, sc, mf_guid(0x696442be, 0xa72e, 0x4059, 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad));
            (void)m.write_ptr(sc + 16, 0);
            d3d12 = rt.query(m, a.p(1), sc, sc + 16) == S_OK_HR;
            const GuestAddr r = static_cast<GuestAddr>(m.read_ptr(sc + 16).value_or(0));
            if (r) (void)rt.release(m, r);
            rt.task_free(sc);
        }
        if (!d3d12) return E_POINTER_HR;  // "(ID3D11Texture2D, NULL) -> 80004003", "cross BGRA 64x32 ... -> 80004003"
        // A real ID3D12Resource: the buffer needs D3D12 (not on this branch).
        unimplemented_once("MFCreateDXGICrossAdapterBuffer: a Direct3D 12 resource");
        return E_NOTIMPL_HR;
    });

    // ---- buffers over a guest surface / bitmap (mfapi.h; mf_object_buffers.hpp) --
    // HRESULT MFCreateDXSurfaceBuffer(REFIID riid, IUnknown* punkSurface,
    //     BOOL fBottomUpWhenLinear, IMFMediaBuffer** ppBuffer)
    b.hr("MFCreateDXSurfaceBuffer", "ppdp", [&mgr](Marshaler& m, const Args& a) {
        return mf_create_dx_surface_buffer(mgr.runtime(), m, a.p(0), a.p(1), a.d(2) != 0, a.p(3));
    });
    // HRESULT MFCreateWICBitmapBuffer(REFIID riid, IUnknown* punkSurface, IMFMediaBuffer** ppBuffer)
    b.hr("MFCreateWICBitmapBuffer", "ppp", [&mgr](Marshaler& m, const Args& a) {
        return mf_create_wic_bitmap_buffer(mgr.runtime(), m, a.p(0), a.p(1), a.p(2));
    });

    // ---- media extension activate (mfidl.h; mf_extension_activate.hpp) ----------
    // HRESULT MFCreateMediaExtensionActivate(PCWSTR szActivatableClassId,
    //     IUnknown* pConfiguration, REFIID riid, LPVOID* ppvObject)
    b.hr("MFCreateMediaExtensionActivate", "pppp", [&mgr](Marshaler& m, const Args& a) {
        return mf_create_media_extension_activate(mgr, m, a.p(0), a.p(1), a.p(2), a.p(3));
    });

    // ---- mux streams (mfapi.h NTDDI_WIN10_RS2; mf_mux_stream.hpp) ---------------
    // HRESULT MFCreateMuxStreamAttributes(IMFCollection* pAttributesToMux, IMFAttributes** ppMuxAttribs)
    b.hr("MFCreateMuxStreamAttributes", "pp", [&mgr](Marshaler& m, const Args& a) {
        return mf_create_mux_stream(mgr, m, MfMuxKind::Attributes, a.p(0), a.p(1));
    });
    // HRESULT MFCreateMuxStreamMediaType(IMFCollection* pMediaTypesToMux, IMFMediaType** ppMuxMediaType)
    b.hr("MFCreateMuxStreamMediaType", "pp", [&mgr](Marshaler& m, const Args& a) {
        return mf_create_mux_stream(mgr, m, MfMuxKind::MediaType, a.p(0), a.p(1));
    });
    // HRESULT MFCreateMuxStreamSample(IMFCollection* pSamplesToMux, IMFSample** ppMuxSample)
    b.hr("MFCreateMuxStreamSample", "pp", [&mgr](Marshaler& m, const Args& a) {
        return mf_create_mux_stream(mgr, m, MfMuxKind::Sample, a.p(0), a.p(1));
    });

    // HRESULT MFCreatePropertiesFromMediaType(IMFMediaType* pMediaType, REFIID riid, IUnknown** ppv)
    // (mfapi.h): a Windows.Media.MediaProperties object (mf_media_properties).
    b.hr("MFCreatePropertiesFromMediaType", "ppp", [&mgr](Marshaler& m, const Args& a) {
        return mf_create_properties_from_media_type(mgr, m, a.p(0), a.p(1), a.p(2));
    });

    // ---- property store (mfidl.h) ------------------------------------------------
    // HRESULT CreatePropertyStore(IPropertyStore** ppStore)
    b.hr("CreatePropertyStore", "p", [&mgr](Marshaler& m, const Args& a) {
        return mf_create_property_store(mgr.runtime(), m, a.p(0));
    });
}

void register_sample_exports(Builder& b, MfPlatManager& mgr) {
    // ---- combined samples (mfapi.h, NTDDI_WIN10_VB) -----------------------------
    // HRESULT MFCombineSamples(IMFSample* pSample, IMFSample* pSampleToAdd,
    //     DWORD dwMaxMergedDurationInMS, BOOL* pMerged)
    b.hr("MFCombineSamples", "ppdp", [&mgr](Marshaler& m, const Args& a) {
        if (m.read_u32(a.p(3)).is_err()) {
            (void)m.raise_access_violation(true, a.p(3));  // "combine NULL merged: exception c0000005"
            return E_POINTER_HR;
        }
        auto s = mgr.samples().find(a.p(0));
        auto add = mgr.samples().find(a.p(1));
        if (!s || !add) {
            unimplemented_once("MFCombineSamples: a sample Vitreo did not create");
            return E_NOTIMPL_HR;
        }
        const auto t = s->sample_time(), d = s->sample_duration();
        const auto at = add->sample_time(), ad = add->sample_duration();
        // "combine into empty / into untimed -> merged=0": the base needs
        // buffers, a time and a duration. A merged duration reaching the cap
        // is refused ("combine exactly 15 ms -> merged=0", "over the 15 ms
        // cap -> merged=0"). A sample is never merged into itself.
        bool merge = s != add && t && d && at && ad && !s->buffers().empty() &&
                     *d + *ad < static_cast<i64>(a.d(2)) * 10000;
        if (merge) s->absorb(*add);
        (void)m.write_u32(a.p(3), merge ? 1u : 0u);
        return S_OK_HR;
    });
    // HRESULT MFSplitSample(IMFSample* pSample, IMFSample** pOutputSamples,
    //     DWORD dwOutputSampleMaxCount, DWORD* pdwOutputSampleCount)
    b.hr("MFSplitSample", "ppdp", [&mgr](Marshaler& m, const Args& a) {
        const GuestAddr count = a.p(3);
        if (m.read_u32(count).is_err()) {
            (void)m.raise_access_violation(true, count);  // "split NULL count: exception c0000005"
            return E_POINTER_HR;
        }
        auto s = mgr.samples().find(a.p(0));
        if (!s) {
            unimplemented_once("MFSplitSample: a sample Vitreo did not create");
            return E_NOTIMPL_HR;
        }
        const u32 max = a.d(2);
        const usize ps = m.cpu_is_64bit() ? 8u : 4u;
        const usize parts = s->part_count();
        if (parts == 0) {
            // Not combined: no buffers -> nothing ("MFSplitSample(single) ->
            // count=0"); else the sample itself ("split AddBuffer pair ->
            // count=1 ... buffers=2").
            if (s->buffers().empty()) return store_out(m, count, 0) ? S_OK_HR : E_POINTER_HR;
            if (max < 1) {
                (void)store_out(m, count, 0);
                return kInsufficientBufferHr;
            }
            mgr.runtime().add_ref(m, a.p(0));
            (void)m.write_ptr(a.p(1), a.p(0));
            return store_out(m, count, 1) ? S_OK_HR : E_POINTER_HR;
        }
        if (max < parts) {
            (void)store_out(m, count, 0);  // "(combined, max 1) -> 8007007a count=0"
            return kInsufficientBufferHr;
        }
        auto rest = s->take_parts();
        // "split third 0 identity=same": the first output is the sample.
        mgr.runtime().add_ref(m, a.p(0));
        (void)m.write_ptr(a.p(1), a.p(0));
        u32 n = 1;
        for (auto& [part, bufs] : rest) {
            const GuestAddr slot = a.p(1) + n * ps;
            u32 hr = mgr.samples().create(m, slot);
            auto o = hr_failed(hr) ? nullptr : mgr.samples().find(static_cast<GuestAddr>(m.read_ptr(slot).value_or(0)));
            for (GuestAddr bu : bufs) {
                if (o) o->add_buffer(m, bu);       // AddRef for the new sample
                (void)mgr.runtime().release(m, bu);  // the reference the split-off part held
            }
            if (!o) {
                (void)store_out(m, count, n);
                return hr_failed(hr) ? hr : 0x8007000Eu;
            }
            // "split third 1: ... time=100000 duration=100000 ... flags=0".
            o->set_sample_time(part.time);
            o->set_sample_duration(part.duration);
            ++n;
        }
        return store_out(m, count, n) ? S_OK_HR : E_POINTER_HR;
    });
}

}  // namespace

DllExports create_mfplat_inventory_exports(MfPlatManager& mgr) {
    DllExports exports;
    Builder b{exports};
    MfMediaTypeHelpers& ty = mgr.types();

    register_video_info_and_wrap_exports(b, ty);
    register_half_float_and_dxva_exports(b);
    register_content_protection_exports(b);
    register_header_and_property_type_exports(b, mgr, ty);
    register_attribute_stream_exports(b, mgr);
    register_buffer_and_object_exports(b, mgr);
    register_sample_exports(b, mgr);
    return exports;
}

}  // namespace vitreo::winapi::mfplat
