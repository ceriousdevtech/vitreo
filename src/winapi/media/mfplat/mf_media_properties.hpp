// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_media_properties.hpp
/// @brief The Windows Runtime media properties mfplat.dll exchanges with
/// IMFMediaType: MFCreatePropertiesFromMediaType's
/// Windows.Media.MediaProperties.{Video,Audio,Image,Container,TimedMetadata}EncodingProperties
/// objects, the MediaPropertySet they carry (IMap<Guid, Object>, its view,
/// iterator and key-value pairs), MediaRatio, the IReference<T> /
/// IReferenceArray<UInt8> value boxes, their weak references, and the
/// reverse conversion MFCreateMediaTypeFromProperties performs.
///
/// Contract sources: mfapi.h (MFCreatePropertiesFromMediaType,
/// MFCreateMediaTypeFromProperties); Learn "Windows.Media.MediaProperties"
/// (MediaEncodingSubtypes, the *EncodingProperties classes, MediaRatio,
/// MediaPropertySet), "IPropertyValue" (conversions: TYPE_E_TYPEMISMATCH,
/// DISP_E_OVERFLOW), "IMap<K,V>" / "IIterator<T>" (E_BOUNDS,
/// E_CHANGED_STATE); the C vtables of winrt/windows.media.mediaproperties.h,
/// winrt/windows.foundation.h and weakreference.h (mf_vtable_table.inc).
/// Behaviour from winoracle, both ABIs identical:
/// tests/oracle_data/mf_m7_winrt_probe, mf_m7_winrt_more_probe,
/// mf_m7_winrt_third_probe and mf_m7_winrt_fourth_probe (*.expected):
/// - the object per major type (Video, Audio, Image, Binary = timed
///   metadata; any other major MF_E_INVALIDMEDIATYPE; a missing major or
///   subtype MF_E_ATTRIBUTENOTFOUND), its constructor items (video:
///   major + MF_MT_INTERLACE_MODE 2; audio / image / timed: major;
///   container: MF_TRANSCODE_TOPOLOGYMODE 1) and the type's items as boxes
///   (UINT32, UINT64, DOUBLE, GUID, string, a non-empty blob; IUnknown and
///   empty blobs dropped);
/// - the property set's order: FNV-1a (32-bit) over the key's 16 bytes, 17
///   bins, a new key at the head of its bin, iteration bin by bin; more than
///   2.25 x bins keys rehash to the first table prime above count / 0.75,
///   fewer than 0.25 x bins (when that is at least 17) shrink the same way
///   (recorded growth 17 -> 53 -> 163 and shrink 163 -> 53);
/// - QueryInterface / GetIids / class names / trust level of every object;
/// - the facets and the keys they read and write, subtype names and the
///   "GUID string" subtype mode, and the per-key conversions of
///   MFCreateMediaTypeFromProperties.
///
/// Deviation (documentation gap approved by the user): Windows' video object
/// lists and answers the undocumented {d3fe4147-978a-4943-a6c0-80021842eacd};
/// no SDK header or metadata declares it, so Vitreo neither lists it in
/// GetIids nor answers its QueryInterface (E_NOINTERFACE, one UNIMPLEMENTED
/// line).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"

#include "winapi/media/mfplat/mf_attribute_store.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline mfplat {

class MfPlatManager;

/// HRESULT MFCreatePropertiesFromMediaType(IMFMediaType* pMediaType, REFIID riid, IUnknown** ppv)
/// with @p type / @p riid / @p out the guest arguments.
[[nodiscard]] u32 mf_create_properties_from_media_type(MfPlatManager& mgr, Marshaler& m, GuestAddr type,
                                                       GuestAddr riid, GuestAddr out);

/// MFCreateMediaTypeFromProperties after its argument and QueryInterface
/// checks: @p map is an IMap<Guid, Object> (one reference, released here);
/// writes the new IMFMediaType to @p out.
[[nodiscard]] u32 mf_media_type_from_property_map(MfPlatManager& mgr, Marshaler& m, GuestAddr map, GuestAddr out);

/// HRESULT RoGetActivationFactory(activatableClassId, iid, factory) for the
/// Windows.Media.MediaProperties runtime classes (combase routes them here
/// at M7; mf_media_properties_factory.cpp): the activation factory of
/// Video / Audio / Image / Container / TimedMetadataEncodingProperties,
/// MediaPropertySet, MediaEncodingSubtypes and the H264 / Hevc / Mpeg2 /
/// Vp9 / Av1 ProfileIds, as the interface @p riid. nullopt when
/// @p class_id is none of them (combase answers it as before).
[[nodiscard]] std::optional<u32> mf_get_media_properties_factory(MfPlatManager& mgr, Marshaler& m,
                                                                 std::u16string_view class_id, GuestAddr riid,
                                                                 GuestAddr out);

// ---- shared with mf_media_properties_factory.cpp ------------------------------------

class MfRuntime;
enum class MfIface : u32;

/// The encoding-properties classes.
enum class MfWinrtClass : u8 { Video, Audio, Image, Container, Timed };

/// One item of a new encoding-properties object (a UINT32 / UINT64 /
/// GUID / byte-array box).
struct MfWinrtItem {
    enum class T : u8 { UInt32, UInt64, Guid, Bytes } type{T::UInt32};
    MfGuid key{};
    u64 u{0};
    MfGuid g{};
    std::vector<u8> bytes;
};

/// A new object of @p cls holding @p items (inserted in that order), as
/// its interface @p iface (one reference) in @p cell.
[[nodiscard]] u32 mf_winrt_make_properties(MfRuntime& rt, Marshaler& m, MfWinrtClass cls,
                                           const std::vector<MfWinrtItem>& items, MfIface iface, GuestAddr& cell);
/// A new, empty MediaPropertySet (its IMap cell).
[[nodiscard]] u32 mf_winrt_make_property_set(MfRuntime& rt, Marshaler& m, GuestAddr& cell);
struct MfWinrtSubtype {
    MfGuid guid;
};
/// A subtype name of @p cls's MediaEncodingSubtypes table (any case) or a
/// GUID string, as put_Subtype reads it.
[[nodiscard]] std::optional<MfWinrtSubtype> mf_winrt_subtype(MfWinrtClass cls, std::u16string_view text);
/// The text of an HSTRING (NULL: empty) through the HSTRING services.
[[nodiscard]] std::optional<std::u16string> mf_winrt_read_hstring(MfRuntime& rt, Marshaler& m, GuestAddr hs);

}  // namespace vitreo::winapi::mfplat
