// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_media_type_helpers.hpp
/// @brief The guest-facing media-type helpers of mfplat.dll: every
/// MFInitMediaTypeFrom* / MFCreate*FromMFMediaType export, the
/// MFStandardVideoFormat initialisers, IMFAudioMediaType /
/// IMFVideoMediaType, and IMFMediaType::GetRepresentation /
/// FreeRepresentation. The conversions themselves live in
/// mf_media_type_convert (pure); this layer reads and writes guest memory,
/// any IMFMediaType (Vitreo's or the guest's, through its vtable), and
/// hands out CoTaskMem blocks the caller frees.
///
/// Contract sources: Learn (each export's page, IMFAudioMediaType,
/// IMFVideoMediaType, IMFMediaType::GetRepresentation); SDK mfapi.h /
/// mfobjects.h / strmif.h (AM_MEDIA_TYPE: 88 bytes on x64, 72 on x86);
/// recordings mf_platform_probe and mf_m1_types_probe{64,32}.expected.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"

#include <mutex>
#include <vector>

namespace vitreo::winapi::inline mfplat {

/// A GUID passed by value: a pointer to a copy on x64 (one slot), four
/// stack slots on x86. Returns the guid and advances @p index past it.
[[nodiscard]] MfGuid mf_read_guid_arg(Marshaler& m, usize& index);

/// AM_MEDIA_TYPE in guest memory (strmif.h): pUnk, cbFormat and pbFormat
/// sit at 64/72/80 on x64 and 60/64/68 on x86.
[[nodiscard]] u32 mf_am_struct_size(bool is64);
/// Writes @p am at @p at; pbFormat is a new CoTaskMem block (NULL when
/// empty), pUnk NULL.
[[nodiscard]] u32 mf_write_am(MfRuntime& rt, Marshaler& m, GuestAddr at, const mfconv::AmMediaType& am);
[[nodiscard]] bool mf_read_am(Marshaler& m, GuestAddr at, mfconv::AmMediaType& out);

/// IMFMediaType::GetRepresentation / IMFVideoMediaType::GetVideoRepresentation
/// on @p items: AM_MEDIA_TYPE_REPRESENTATION, FORMAT_VideoInfo,
/// FORMAT_VideoInfo2 and FORMAT_MFVideoFormat (recorded); every other GUID
/// is MF_E_UNSUPPORTED_REPRESENTATION. A NULL @p ppv is the recorded access
/// violation.
[[nodiscard]] u32 mf_get_representation(MfRuntime& rt, Marshaler& m, const mfconv::Items& items,
                                        const MfGuid& rep, GuestAddr ppv, i32 stride);
/// FreeRepresentation: frees the block and its pbFormat (CoTaskMemFree).
[[nodiscard]] u32 mf_free_representation(MfRuntime& rt, Marshaler& m, const MfGuid& rep, GuestAddr pv);

/// IMFAudioMediaType (MFCreateAudioMediaType): IMFMediaType + GetAudioFormat.
class MfAudioMediaTypeObject final : public MfMediaTypeObject {
public:
    explicit MfAudioMediaTypeObject(MfRuntime& rt) : MfMediaTypeObject(rt) {}
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

protected:
    [[nodiscard]] MfIface attribute_cell() const override { return MfIface::AudioMediaType; }

private:
    std::mutex m_view_mutex;
    std::vector<GuestAddr> m_views;  // every block GetAudioFormat handed out
};

/// IMFVideoMediaType (MFCreateVideoMediaType*): IMFMediaType +
/// GetVideoFormat + GetVideoRepresentation.
class MfVideoMediaTypeObject final : public MfMediaTypeObject {
public:
    explicit MfVideoMediaTypeObject(MfRuntime& rt) : MfMediaTypeObject(rt) {}
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

protected:
    [[nodiscard]] MfIface attribute_cell() const override { return MfIface::VideoMediaType; }

private:
    std::mutex m_view_mutex;
    std::vector<GuestAddr> m_views;
};

/// The media-type helper exports. Each mirrors one export's parameters; a
/// "type" is any IMFMediaType cell.
class MfMediaTypeHelpers {
public:
    explicit MfMediaTypeHelpers(MfRuntime& rt) : m_rt(rt) {}

    [[nodiscard]] u32 init_from_wave_format_ex(Marshaler& m, GuestAddr type, GuestAddr wfx, u32 cb);
    [[nodiscard]] u32 create_wave_format_ex(Marshaler& m, GuestAddr type, GuestAddr out_wfx, GuestAddr out_cb,
                                            u32 flags);
    [[nodiscard]] u32 init_from_video_info_header(Marshaler& m, GuestAddr type, GuestAddr vih, u32 cb,
                                                  GuestAddr subtype, bool v2);
    [[nodiscard]] u32 init_from_mpeg_video_info(Marshaler& m, GuestAddr type, GuestAddr info, u32 cb,
                                                GuestAddr subtype, bool mpeg2);
    [[nodiscard]] u32 init_from_mf_video_format(Marshaler& m, GuestAddr type, GuestAddr fmt, u32 cb);
    [[nodiscard]] u32 create_mf_video_format(Marshaler& m, GuestAddr type, GuestAddr out_fmt, GuestAddr out_cb);
    [[nodiscard]] u32 init_video_format(Marshaler& m, GuestAddr fmt, u32 standard);
    [[nodiscard]] u32 init_video_format_rgb(Marshaler& m, GuestAddr fmt, u32 w, u32 h, u32 d3dfmt);
    [[nodiscard]] u32 create_video_media_type_from_subtype(Marshaler& m, GuestAddr subtype, GuestAddr out);
    [[nodiscard]] u32 create_video_media_type(Marshaler& m, GuestAddr fmt, GuestAddr out);
    /// MFCreateVideoMediaTypeFromVideoInfoHeader(2) (inventory): a new
    /// IMFVideoMediaType holding what MFInitMediaTypeFromVideoInfoHeader(2)
    /// writes, then (VIDEOINFOHEADER only) the caller's pixel aspect ratio
    /// and interlace mode. @p par_x / @p par_y / @p interlace are ignored for
    /// @p v2 (VIDEOINFOHEADER2 carries them).
    [[nodiscard]] u32 create_video_type_from_video_info(Marshaler& m, GuestAddr vih, u32 cb, u32 par_x, u32 par_y,
                                                        u32 interlace, u64 flags, GuestAddr subtype, GuestAddr out,
                                                        bool v2);
    /// MFCreateVideoMediaTypeFromBitMapInfoHeaderEx: NULL header or out is
    /// E_POINTER (mf_m7_more_probe "BmihEx NULL header / NULL out -> 80004003").
    [[nodiscard]] u32 create_video_type_from_bitmap_info(Marshaler& m, GuestAddr bmih, u32 cb,
                                                         const mfconv::BitmapTypeArgs& a, GuestAddr out);
    /// MFCreateMediaTypeFromRepresentation(guidRepresentation, pv, ppIMediaType):
    /// AM_MEDIA_TYPE_REPRESENTATION only (mf_m7_probe "FromRepresentation(...)").
    [[nodiscard]] u32 create_from_representation(Marshaler& m, const MfGuid& rep, GuestAddr pv, GuestAddr out);
    [[nodiscard]] u32 create_audio_media_type(Marshaler& m, GuestAddr wfx, GuestAddr out);
    /// MFCreateAMMediaTypeFromMFMediaType(pMFType, guidFormatBlockType, ppAMType).
    [[nodiscard]] u32 create_am_media_type(Marshaler& m, GuestAddr type, const MfGuid& format, GuestAddr out);
    /// MFInitAMMediaTypeFromMFMediaType(pMFType, guidFormatBlockType, pAMType).
    [[nodiscard]] u32 init_am_media_type(Marshaler& m, GuestAddr type, const MfGuid& format, GuestAddr am);
    [[nodiscard]] u32 init_from_am_media_type(Marshaler& m, GuestAddr type, GuestAddr am);
    /// MFCompareFullToPartialMediaType: the BOOL it returns.
    [[nodiscard]] u32 compare_full_to_partial(Marshaler& m, GuestAddr full, GuestAddr partial);
    [[nodiscard]] u32 average_time_to_frame_rate(Marshaler& m, u64 avg, GuestAddr num, GuestAddr den);
    /// MFGetUncompressedVideoFormat: the DWORD it returns.
    [[nodiscard]] u32 get_uncompressed_video_format(Marshaler& m, GuestAddr fmt);

    /// MFWrapMediaType(pOrig, MajorType, SubType, ppWrap): a new IMFMediaType
    /// of {MF_MT_MAJOR_TYPE, MF_MT_WRAPPED_TYPE = pOrig as an attribute blob,
    /// MF_MT_SUBTYPE}, in that item order (mf_m7_probe "MFWrapMediaType(NV12,
    /// Protected, sub) count -> 00000000 3", "MF_MT_WRAPPED_TYPE ... blob
    /// len=168"). A NULL pOrig faults ("(NULL orig): exception c0000005").
    [[nodiscard]] u32 wrap_media_type(Marshaler& m, GuestAddr orig, GuestAddr major, GuestAddr sub, GuestAddr out);
    /// MFUnwrapMediaType(pWrap, ppOrig): a new IMFMediaType from
    /// MF_MT_WRAPPED_TYPE ("unwrapped IsEqual flags=0xf identity=other");
    /// MF_E_ATTRIBUTENOTFOUND and *ppOrig NULL when absent ("(not wrapped)
    /// -> c00d36e6 null").
    [[nodiscard]] u32 unwrap_media_type(Marshaler& m, GuestAddr wrap, GuestAddr out);

    /// Every item of any IMFMediaType (nullopt + @p hr on a guest failure).
    [[nodiscard]] std::optional<mfconv::Items> read_type(Marshaler& m, GuestAddr type, u32& hr);
    /// Replace every item of any IMFMediaType with @p items.
    [[nodiscard]] u32 write_type(Marshaler& m, GuestAddr type, const mfconv::Items& items);

private:
    [[nodiscard]] u32 publish_type(Marshaler& m, std::shared_ptr<MfMediaTypeObject> obj, MfIface iface,
                                   const mfconv::Items& items, GuestAddr out);
    MfRuntime& m_rt;
};

} // namespace vitreo::winapi::mfplat
