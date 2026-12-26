// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_media_properties_factory.cpp
/// @brief The activation factories of the Windows.Media.MediaProperties
/// runtime classes (RoGetActivationFactory / RoActivateInstance through
/// combase): IActivationFactory and the static factory methods of
/// Video / Audio / Image / TimedMetadataEncodingProperties,
/// ContainerEncodingProperties and MediaPropertySet (activation only), the
/// MediaEncodingSubtypes names and the H264 / Hevc / Mpeg2 / Vp9 / Av1
/// ProfileIds.
///
/// Contract sources: winrt/windows.media.mediaproperties.h (the classes'
/// activation and statics interfaces, their C vtables in
/// mf_vtable_table.inc), activation.h (IActivationFactory), Learn
/// "Windows.Media.MediaProperties" (the classes, MediaEncodingSubtypes,
/// the ProfileIds), mmreg.h (MPEGLAYER3WAVEFORMAT, HEAACWAVEINFO) and ISO
/// 14496-3 (AudioSpecificConfig). Behaviour from winoracle, both ABIs
/// identical: tests/oracle_data/mf_m7_winrt_sixth_probe (every factory as
/// every interface, its identity, ActivateInstance, every static method),
/// mf_m7_winrt_seventh_probe (the audio methods over a rate / channel /
/// bitrate grid), mf_m7_winrt_eighth_probe (CreateMp3's block size over
/// every bitrate) and mf_m7_winrt_ninth_probe (CreateUncompressed over
/// every subtype name).
///
/// Deviation: ActivateInstance(NULL) on the MediaPropertySet,
/// MediaEncodingSubtypes and ProfileIds factories faults on Windows (an
/// access violation, "ActivateInstance(NULL) faults"); here it returns
/// E_POINTER.

#include "winapi/media/mfplat/mf_media_properties.hpp"

#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 S_OK_ = 0;
constexpr u32 E_NOTIMPL_ = 0x80004001u;
constexpr u32 E_POINTER_ = 0x80004003u;
constexpr u32 E_INVALIDARG_ = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_ = 0x8007000Eu;
constexpr u32 E_ILLEGAL_METHOD_CALL_ = 0x8000000Eu;
constexpr u32 E_ARITHMETIC_OVERFLOW_ = 0x80070216u;  // HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW)
constexpr u32 MF_E_INVALIDMEDIATYPE_ = 0xC00D36B4u;

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

constexpr MfGuid fourcc(u32 f) { return mf_guid(f, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71); }

// Item keys (mfapi.h), and the undocumented key every compressed class
// object of a static method carries ("[CreateH264]  [0] {23e5cad8-...} u32 1").
constexpr MfGuid kMajorType = mf_guid(0x48eba18e, 0xf8c9, 0x4687, 0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f);
constexpr MfGuid kSubtype = mf_guid(0xf7e34c9a, 0x42e8, 0x4714, 0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5);
constexpr MfGuid kInterlaceMode = mf_guid(0xe2724bb8, 0xe676, 0x4806, 0xb4, 0xb2, 0xa8, 0xd6, 0xef, 0xb4, 0x4c, 0xcd);
constexpr MfGuid kFrameSize = mf_guid(0x1652c33d, 0xd6b2, 0x4012, 0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d);
constexpr MfGuid kProfile = mf_guid(0xad76a80b, 0x2d5c, 0x4e0b, 0xb3, 0x75, 0x64, 0xe5, 0x20, 0x13, 0x70, 0x36);
constexpr MfGuid kCompressed = mf_guid(0x3afd0cee, 0x18f2, 0x4ba5, 0xa1, 0x10, 0x8b, 0xea, 0x50, 0x2e, 0x1f, 0x92);
constexpr MfGuid kAllIndependent = mf_guid(0xc9173739, 0x5e56, 0x461c, 0xb7, 0x13, 0x46, 0xfb, 0x99, 0x5c, 0xb9, 0x5f);
constexpr MfGuid kStaticItem = mf_guid(0x23e5cad8, 0xa3fc, 0x4f0f, 0x97, 0xc3, 0xdf, 0xf5, 0x1d, 0x03, 0xbc, 0x92);
constexpr MfGuid kUserData = mf_guid(0xb6bc765f, 0x4c3b, 0x40a4, 0xbd, 0x51, 0x25, 0x35, 0xb6, 0x6f, 0xe0, 0x9d);
constexpr MfGuid kNumChannels = mf_guid(0x37e48bf5, 0x645e, 0x4c5b, 0x89, 0xde, 0xad, 0xa9, 0xe2, 0x9b, 0x69, 0x6a);
constexpr MfGuid kSamplesPerSecond = mf_guid(0x5faeeae7, 0x0290, 0x4c31, 0x9e, 0x8a, 0xc5, 0x34, 0xf6, 0x8d, 0x9d, 0xba);
constexpr MfGuid kAvgBytesPerSecond = mf_guid(0x1aab75c8, 0xcfef, 0x451c, 0xab, 0x95, 0xac, 0x03, 0x4b, 0x8e, 0x17, 0x31);
constexpr MfGuid kBitsPerSample = mf_guid(0xf2deb57f, 0x40fa, 0x4764, 0xaa, 0x33, 0xed, 0x4f, 0x2d, 0x1f, 0xf6, 0x69);
constexpr MfGuid kBlockAlignment = mf_guid(0x322de230, 0x9eeb, 0x43bd, 0xab, 0x7a, 0xff, 0x41, 0x22, 0x51, 0x54, 0x1d);
constexpr MfGuid kChannelMask = mf_guid(0x55fb5765, 0x644a, 0x4caf, 0x84, 0x79, 0x93, 0x89, 0x83, 0xbb, 0x15, 0x88);
constexpr MfGuid kAacPayloadType = mf_guid(0xbfbabe79, 0x7434, 0x4d1c, 0x94, 0xf0, 0x72, 0xa3, 0xb9, 0xe1, 0x71, 0x88);
constexpr MfGuid kAacProfileLevel = mf_guid(0x7632f0e6, 0x9538, 0x4d61, 0xac, 0xda, 0xea, 0x29, 0xc8, 0xc1, 0x44, 0x56);
constexpr MfGuid kTranscodeTopologyMode = mf_guid(0x3e3df610, 0x394a, 0x40b2, 0x9d, 0xea, 0x3b, 0xab, 0x65, 0x0b, 0xeb, 0xf2);

constexpr MfGuid kMajorVideo = fourcc(0x73646976);
constexpr MfGuid kMajorAudio = fourcc(0x73647561);
constexpr MfGuid kMajorImage = mf_guid(0x72178c23, 0xe45b, 0x11d5, 0xbc, 0x2a, 0x00, 0xb0, 0xd0, 0xf3, 0xf4, 0xab);
constexpr MfGuid kMajorBinary = mf_guid(0x72178c25, 0xe45b, 0x11d5, 0xbc, 0x2a, 0x00, 0xb0, 0xd0, 0xf3, 0xf4, 0xab);

// Subtypes the static methods name.
constexpr MfGuid kH264Es = mf_guid(0x3f40f4f0, 0x5622, 0x4ff8, 0xb6, 0xd8, 0xa1, 0x7a, 0x58, 0x4b, 0xee, 0x5e);
constexpr MfGuid kMpeg2Video = mf_guid(0xe06d8026, 0xdb46, 0x11cf, 0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea);
constexpr MfGuid kJpeg = mf_guid(0x19e4a5aa, 0x5662, 0x4fc5, 0xa0, 0xc0, 0x17, 0x58, 0x02, 0x8e, 0x10, 0x57);
constexpr MfGuid kPng = mf_guid(0x1b7cfaf4, 0x713f, 0x473c, 0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf);
constexpr MfGuid kJpegXr = mf_guid(0x57a37caa, 0x367a, 0x4540, 0x91, 0x6b, 0xf1, 0x83, 0xc5, 0x09, 0x3a, 0x4b);
constexpr MfGuid kBmp = mf_guid(0x0af1d87e, 0xfcfe, 0x4188, 0xbd, 0xeb, 0xa7, 0x90, 0x64, 0x71, 0xcb, 0xe3);
constexpr MfGuid kHeif = mf_guid(0xe1e62521, 0x6787, 0x405b, 0xa3, 0x39, 0x50, 0x07, 0x15, 0xb5, 0x76, 0x3f);
constexpr MfGuid kPgs = mf_guid(0x71f40e4a, 0x1278, 0x4442, 0xb3, 0x0d, 0x39, 0xdd, 0x1d, 0x77, 0x22, 0xbc);
constexpr MfGuid kSrt = mf_guid(0x5e467f2e, 0x77ca, 0x4ca5, 0x83, 0x91, 0xd1, 0x42, 0xed, 0x4b, 0x76, 0xc8);
constexpr MfGuid kSsa = mf_guid(0x57176a1b, 0x1a9e, 0x4eea, 0xab, 0xef, 0xc6, 0x17, 0x60, 0x19, 0x8a, 0xc4);
constexpr MfGuid kVobSub = mf_guid(0x6b8e40f4, 0x8d2c, 0x4ced, 0xad, 0x91, 0x59, 0x60, 0xe4, 0x5b, 0x44, 0x33);

// ---- the classes ------------------------------------------------------------------

enum class Cls : u8 {
    Video, Audio, Image, Container, Timed, PropertySet, Subtypes, H264Ids, HevcIds, Mpeg2Ids, Vp9Ids, Av1Ids, Count
};

struct ClassInfo {
    std::u16string_view name;
    std::vector<MfIface> statics;  // after IActivationFactory, in GetIids order
};
const ClassInfo& info(Cls c) {
    static const ClassInfo kInfo[] = {
        {u"Windows.Media.MediaProperties.VideoEncodingProperties",
         {MfIface::VideoEncodingPropertiesStatics, MfIface::VideoEncodingPropertiesStatics2,
          MfIface::VideoEncodingPropertiesStatics3}},
        {u"Windows.Media.MediaProperties.AudioEncodingProperties",
         {MfIface::AudioEncodingPropertiesStatics, MfIface::AudioEncodingPropertiesStatics2}},
        {u"Windows.Media.MediaProperties.ImageEncodingProperties",
         {MfIface::ImageEncodingPropertiesStatics, MfIface::ImageEncodingPropertiesStatics2,
          MfIface::ImageEncodingPropertiesStatics3}},
        {u"Windows.Media.MediaProperties.ContainerEncodingProperties", {}},
        {u"Windows.Media.MediaProperties.TimedMetadataEncodingProperties",
         {MfIface::TimedMetadataEncodingPropertiesStatics}},
        {u"Windows.Media.MediaProperties.MediaPropertySet", {}},
        {u"Windows.Media.MediaProperties.MediaEncodingSubtypes",
         {MfIface::MediaEncodingSubtypesStatics, MfIface::MediaEncodingSubtypesStatics2,
          MfIface::MediaEncodingSubtypesStatics3, MfIface::MediaEncodingSubtypesStatics4,
          MfIface::MediaEncodingSubtypesStatics5, MfIface::MediaEncodingSubtypesStatics6,
          MfIface::MediaEncodingSubtypesStatics7}},
        {u"Windows.Media.MediaProperties.H264ProfileIds", {MfIface::H264ProfileIdsStatics}},
        {u"Windows.Media.MediaProperties.HevcProfileIds", {MfIface::HevcProfileIdsStatics}},
        {u"Windows.Media.MediaProperties.Mpeg2ProfileIds", {MfIface::Mpeg2ProfileIdsStatics}},
        {u"Windows.Media.MediaProperties.Vp9ProfileIds", {MfIface::Vp9ProfileIdsStatics}},
        {u"Windows.Media.MediaProperties.Av1ProfileIds", {MfIface::Av1ProfileIdsStatics}},
    };
    return kInfo[static_cast<usize>(c)];
}

// MediaEncodingSubtypes, per statics interface in slot order (Learn
// "MediaEncodingSubtypes"; mf_m7_winrt_more_probe "subtype 1.6 \"Aac\"" ...).
constexpr std::u16string_view kSubtypes1[] = {
    u"Aac", u"AacAdts", u"Ac3", u"AmrNb", u"AmrWb", u"Argb32", u"Asf", u"Avi", u"Bgra8", u"Bmp", u"Eac3",
    u"Float", u"Gif", u"H263", u"H264", u"H264Es", u"Hevc", u"HevcEs", u"Iyuv", u"Jpeg", u"JpegXr", u"Mjpg",
    u"Mpeg", u"Mpeg1", u"Mpeg2", u"Mp3", u"Mpeg4", u"Nv12", u"Pcm", u"Png", u"Rgb24", u"Rgb32", u"Tiff",
    u"Wave", u"Wma8", u"Wma9", u"Wmv3", u"Wvc1", u"Yuy2", u"Yv12"};
constexpr std::u16string_view kSubtypes2[] = {u"Vp9", u"L8", u"L16", u"D16"};
constexpr std::u16string_view kSubtypes3[] = {u"Alac", u"Flac"};
constexpr std::u16string_view kSubtypes4[] = {u"P010"};
constexpr std::u16string_view kSubtypes5[] = {u"Heif"};
constexpr std::u16string_view kSubtypes6[] = {u"Pgs", u"Srt", u"Ssa", u"VobSub"};
constexpr std::u16string_view kSubtypes7[] = {u"Av1"};

// The profile ids (Learn "H264ProfileIds" ... "Av1ProfileIds"; the
// "[profiles ...]" rows): H.264 ConstrainedBaseline 256, Baseline 66,
// Extended 88, Main 77, High 100, High10 110, High422 122, High444 244,
// StereoHigh 128, MultiviewHigh 118; the others number their getters from 1.
constexpr i32 kH264Ids[] = {256, 66, 88, 77, 100, 110, 122, 244, 128, 118};

/// IActivationFactory and the statics of one class.
class MfWinrtFactory final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::WinrtFactory;
    MfWinrtFactory(MfRuntime& rt, Cls cls) : m_rt(rt), m_cls(cls) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] Cls cls() const { return m_cls; }

    /// The Hevc / Vp9 / Av1 ProfileIds factories (contract 15) are agile
    /// and answer IMarshal; the others neither ("[factory HevcProfileIds]
    /// QI IAgileObject -> 00000000", "[factory VideoEncodingProperties] QI
    /// IAgileObject -> 80004002"). None answers IWeakReferenceSource.
    [[nodiscard]] bool agile() const { return m_cls == Cls::HevcIds || m_cls == Cls::Vp9Ids || m_cls == Cls::Av1Ids; }
    [[nodiscard]] bool answers_marshal() const override { return agile(); }

    // IUnknown, IInspectable, IActivationFactory and the class's statics.
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        static constexpr MfGuid kIidIInspectable =
            mf_guid(0xaf86e2e0, 0xb12d, 0x4c6a, 0x9c, 0x5a, 0xd7, 0xaa, 0x65, 0x10, 0x1e, 0x90);
        static constexpr MfGuid kIidIAgileObject =
            mf_guid(0x94ea2b94, 0xe9cc, 0x49e0, 0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90);
        if (iid == kIidIAgileObject) return agile() ? std::optional<MfIface>(MfIface::Unknown) : std::nullopt;
        if (iid == kIidIInspectable || iid == MfObjectTable::iid(MfIface::ActivationFactory))
            return MfIface::ActivationFactory;
        for (MfIface f : info(m_cls).statics)
            if (iid == MfObjectTable::iid(f)) return f;
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        const GuestAddr p = m.arg_ptr(1);
        switch (slot) {
            case 3: return get_iids(m, p, m.arg_ptr(2));
            case 4:  // GetRuntimeClassName: "[factory ...] class 8000000e \"\"" (E_ILLEGAL_METHOD_CALL)
                if (p != 0) (void)m.write_ptr(p, 0);
                return E_ILLEGAL_METHOD_CALL_;
            case 5:  // GetTrustLevel: "trust 00000000 0"
                if (p == 0) return E_POINTER_;
                return m.write_u32(p, 0).is_ok() ? S_OK_ : E_POINTER_;
            default: break;
        }
        if (iface == MfIface::Unknown) return E_NOTIMPL_;  // IAgileObject has no methods of its own
        if (iface == MfIface::ActivationFactory) return slot == 6 ? activate(m, p) : E_NOTIMPL_;
        return statics(iface, slot, m);
    }

private:
    u32 get_iids(Marshaler& m, GuestAddr count, GuestAddr out) {
        if (count == 0 || out == 0) return E_POINTER_;
        std::vector<MfGuid> ids{MfObjectTable::iid(MfIface::ActivationFactory)};
        for (MfIface f : info(m_cls).statics) ids.push_back(MfObjectTable::iid(f));
        const GuestAddr arr = m_rt.task_alloc(16 * ids.size());
        if (arr == 0) return E_OUTOFMEMORY_;
        for (usize i = 0; i < ids.size(); ++i) (void)MfAttributeStore::write_guid(m, arr + 16 * i, ids[i]);
        (void)m.write_u32(count, static_cast<u32>(ids.size()));
        return m.write_ptr(out, arr).is_ok() ? S_OK_ : E_POINTER_;
    }

    static MfWinrtItem u32_item(const MfGuid& k, u32 v) {
        MfWinrtItem i;
        i.key = k;
        i.u = v;
        return i;
    }
    static MfWinrtItem guid_item(const MfGuid& k, const MfGuid& v) {
        MfWinrtItem i;
        i.type = MfWinrtItem::T::Guid;
        i.key = k;
        i.g = v;
        return i;
    }
    static MfWinrtItem bytes_item(const MfGuid& k, std::vector<u8> v) {
        MfWinrtItem i;
        i.type = MfWinrtItem::T::Bytes;
        i.key = k;
        i.bytes = std::move(v);
        return i;
    }

    /// A new object of @p cls with @p items, as @p iface in *out.
    u32 make(Marshaler& m, MfWinrtClass cls, std::vector<MfWinrtItem> items, MfIface iface, GuestAddr out) {
        // The major type and the subtype go in first, then the rest: it
        // decides which of two keys sharing a bin iterates first (a new key
        // heads its bin): "[CreateH264] [2] MPEG2_PROFILE [3] SUBTYPE".
        auto rank = [](const MfWinrtItem& i) { return i.key == kMajorType ? 0 : i.key == kSubtype ? 1 : 2; };
        std::stable_sort(items.begin(), items.end(),
                         [&](const MfWinrtItem& a, const MfWinrtItem& b) { return rank(a) < rank(b); });
        GuestAddr cell = 0;
        const u32 hr = mf_winrt_make_properties(m_rt, m, cls, items, iface, cell);
        if (failed(hr)) return hr;
        return m.write_ptr(out, cell).is_ok() ? S_OK_ : E_POINTER_;
    }

    // ActivateInstance: the classes' parameterless constructors
    // ("[activated video] ... size 2": major + MF_MT_INTERLACE_MODE 2;
    // audio / image / timed: the major; container:
    // MF_TRANSCODE_TOPOLOGYMODE 1; MediaPropertySet: empty). The static-only
    // classes answer E_NOTIMPL ("ActivateInstance -> 80004001 null").
    u32 activate(Marshaler& m, GuestAddr out) {
        if (out == 0) return E_POINTER_;  // "ActivateInstance(NULL) -> 80004003" (the others fault: deviation)
        (void)m.write_ptr(out, 0);
        switch (m_cls) {
            case Cls::Video:
                return make(m, MfWinrtClass::Video,
                            {guid_item(kMajorType, kMajorVideo), u32_item(kInterlaceMode, 2)},
                            MfIface::MediaEncodingProperties, out);
            case Cls::Audio:
                return make(m, MfWinrtClass::Audio, {guid_item(kMajorType, kMajorAudio)},
                            MfIface::MediaEncodingProperties, out);
            case Cls::Image:
                return make(m, MfWinrtClass::Image, {guid_item(kMajorType, kMajorImage)},
                            MfIface::MediaEncodingProperties, out);
            case Cls::Container:
                return make(m, MfWinrtClass::Container, {u32_item(kTranscodeTopologyMode, 1)},
                            MfIface::MediaEncodingProperties, out);
            case Cls::Timed:
                return make(m, MfWinrtClass::Timed, {guid_item(kMajorType, kMajorBinary)},
                            MfIface::MediaEncodingProperties, out);
            case Cls::PropertySet: {
                GuestAddr cell = 0;
                const u32 hr = mf_winrt_make_property_set(m_rt, m, cell);
                if (failed(hr)) return hr;
                return m.write_ptr(out, cell).is_ok() ? S_OK_ : E_POINTER_;
            }
            default: return E_NOTIMPL_;
        }
    }

    u64 statics(MfIface iface, u32 slot, Marshaler& m) {
        switch (iface) {
            case MfIface::VideoEncodingPropertiesStatics:
                if (slot == 6) return video_codec(m, kH264Es, 77, m.arg_ptr(1));    // CreateH264
                if (slot == 7) return video_codec(m, kMpeg2Video, 2, m.arg_ptr(1)); // CreateMpeg2
                if (slot == 8) return video_uncompressed(m, m.arg_ptr(1), m.arg32(2), m.arg32(3), m.arg_ptr(4));
                return E_NOTIMPL_;
            case MfIface::VideoEncodingPropertiesStatics2:  // CreateHevc
                return slot == 6 ? video_codec(m, fourcc(0x53564548), 1, m.arg_ptr(1)) : E_NOTIMPL_;
            case MfIface::VideoEncodingPropertiesStatics3:  // CreateVp9, CreateAv1
                if (slot == 6) return video_codec(m, fourcc(0x30395056), 1, m.arg_ptr(1));
                if (slot == 7) return video_codec(m, fourcc(0x31305641), 1, m.arg_ptr(1));
                return E_NOTIMPL_;
            case MfIface::AudioEncodingPropertiesStatics:
            case MfIface::AudioEncodingPropertiesStatics2:
                if (slot < 6 || slot > (iface == MfIface::AudioEncodingPropertiesStatics ? 10u : 7u)) return E_NOTIMPL_;
                return audio(m, iface == MfIface::AudioEncodingPropertiesStatics ? slot - 6 : slot - 6 + 5, m.arg32(1),
                             m.arg32(2), m.arg32(3), m.arg_ptr(4));
            case MfIface::ImageEncodingPropertiesStatics:  // CreateJpeg, CreatePng, CreateJpegXR
                if (slot == 6) return image(m, kJpeg, m.arg_ptr(1));
                if (slot == 7) return image(m, kPng, m.arg_ptr(1));
                if (slot == 8) return image(m, kJpegXr, m.arg_ptr(1));
                return E_NOTIMPL_;
            case MfIface::ImageEncodingPropertiesStatics2:
                if (slot == 6) {  // CreateUncompressed(MediaPixelFormat): Nv12 0, Bgra8 1, P010 2
                    const u32 f = m.arg32(1);
                    const GuestAddr out = m.arg_ptr(2);
                    if (out == 0) return E_POINTER_;
                    (void)m.write_ptr(out, 0);
                    static constexpr MfGuid kFormats[] = {fourcc(0x3231564e), fourcc(0x15), fourcc(0x30313050)};
                    if (f >= std::size(kFormats)) return MF_E_INVALIDMEDIATYPE_;  // "image 3 -> c00d36b4 null"
                    return image(m, kFormats[f], out);
                }
                return slot == 7 ? image(m, kBmp, m.arg_ptr(1)) : E_NOTIMPL_;
            case MfIface::ImageEncodingPropertiesStatics3:
                return slot == 6 ? image(m, kHeif, m.arg_ptr(1)) : E_NOTIMPL_;
            case MfIface::TimedMetadataEncodingPropertiesStatics:
                if (slot == 6) return timed(m, kPgs, 0, 0, false, m.arg_ptr(1));
                if (slot == 7) return timed(m, kSrt, 0, 0, false, m.arg_ptr(1));
                if (slot == 8) return timed(m, kSsa, m.arg32(1), m.arg_ptr(2), true, m.arg_ptr(3));
                if (slot == 9) return timed(m, kVobSub, m.arg32(1), m.arg_ptr(2), true, m.arg_ptr(3));
                return E_NOTIMPL_;
            case MfIface::MediaEncodingSubtypesStatics: return subtype(m, slot, kSubtypes1);
            case MfIface::MediaEncodingSubtypesStatics2: return subtype(m, slot, kSubtypes2);
            case MfIface::MediaEncodingSubtypesStatics3: return subtype(m, slot, kSubtypes3);
            case MfIface::MediaEncodingSubtypesStatics4: return subtype(m, slot, kSubtypes4);
            case MfIface::MediaEncodingSubtypesStatics5: return subtype(m, slot, kSubtypes5);
            case MfIface::MediaEncodingSubtypesStatics6: return subtype(m, slot, kSubtypes6);
            case MfIface::MediaEncodingSubtypesStatics7: return subtype(m, slot, kSubtypes7);
            case MfIface::H264ProfileIdsStatics: return profile(m, slot, std::size(kH264Ids), true);
            case MfIface::HevcProfileIdsStatics: return profile(m, slot, 22, false);
            case MfIface::Mpeg2ProfileIdsStatics: return profile(m, slot, 5, false);
            case MfIface::Vp9ProfileIdsStatics: return profile(m, slot, 3, false);
            case MfIface::Av1ProfileIdsStatics: return profile(m, slot, 12, false);
            default: return E_NOTIMPL_;
        }
    }

    // CreateH264 / CreateMpeg2 / CreateHevc / CreateVp9 / CreateAv1
    // ("[CreateH264] ... {23e5cad8-...} u32 1, MAJOR, MPEG2_PROFILE 77, SUBTYPE H264ES").
    u32 video_codec(Marshaler& m, const MfGuid& sub, u32 profile, GuestAddr out) {
        if (out == 0) return E_POINTER_;  // "[CreateH264(NULL)] -> 80004003"
        (void)m.write_ptr(out, 0);
        return make(m, MfWinrtClass::Video,
                    {u32_item(kStaticItem, 1), guid_item(kMajorType, kMajorVideo), u32_item(kProfile, profile),
                     guid_item(kSubtype, sub)},
                    MfIface::VideoEncodingProperties, out);
    }

    // CreateUncompressed(subtype, width, height): a video subtype name or a
    // GUID string (else E_INVALIDARG); the class's MAJOR and INTERLACE 2;
    // MF_MT_FRAME_SIZE when either dimension is non-zero; the uncompressed
    // formats add MF_MT_COMPRESSED 0 and MF_MT_ALL_SAMPLES_INDEPENDENT 1,
    // the codecs their default profile (mf_m7_winrt_ninth_probe).
    u32 video_uncompressed(Marshaler& m, GuestAddr hs, u32 w, u32 h, GuestAddr out) {
        if (out == 0) return E_POINTER_;  // "[CreateUncompressed NULL out] -> 80004003"
        (void)m.write_ptr(out, 0);
        auto text = mf_winrt_read_hstring(m_rt, m, hs);
        if (!text || text->empty()) return E_INVALIDARG_;
        auto st = mf_winrt_subtype(MfWinrtClass::Video, *text);
        if (!st) return E_INVALIDARG_;  // "[CreateUncompressed \"bogus\" 0] -> 80070057 null"
        const MfGuid g = st->guid;
        static constexpr MfGuid kUncompressed[] = {fourcc(0x15), fourcc(0x56555949), fourcc(0x3231564e),
                                                   fourcc(0x14), fourcc(0x16), fourcc(0x32595559),
                                                   fourcc(0x32315659), fourcc(0x30313050)};
        std::vector<MfWinrtItem> items;
        const bool raw = std::find(std::begin(kUncompressed), std::end(kUncompressed), g) != std::end(kUncompressed);
        if (raw) items.push_back(u32_item(kCompressed, 0));
        items.push_back(guid_item(kMajorType, kMajorVideo));
        if (raw) items.push_back(u32_item(kAllIndependent, 1));
        items.push_back(u32_item(kInterlaceMode, 2));
        u32 profile = 0;
        if (g == fourcc(0x34363248) || g == kH264Es) profile = 77;
        else if (g == fourcc(0x43564548) || g == fourcc(0x53564548) || g == fourcc(0x30395056) ||
                 g == fourcc(0x31305641))
            profile = 1;
        else if (g == kMpeg2Video) profile = 2;
        if (w != 0 || h != 0) {  // the size before the profile ("[CreateUncompressed \"H264\" 640] [2] PROFILE [3] FRAME_SIZE")
            MfWinrtItem fs;
            fs.type = MfWinrtItem::T::UInt64;
            fs.key = kFrameSize;
            fs.u = (u64{w} << 32) | h;
            items.push_back(fs);
        }
        if (profile != 0) items.push_back(u32_item(kProfile, profile));
        items.push_back(guid_item(kSubtype, g));
        return make(m, MfWinrtClass::Video, std::move(items), MfIface::VideoEncodingProperties, out);
    }

    // The audio methods by index: CreateAac 0, CreateAacAdts 1, CreateMp3 2,
    // CreatePcm 3, CreateWma 4, CreateAlac 5, CreateFlac 6
    // (mf_m7_winrt_seventh_probe, every row).
    u32 audio(Marshaler& m, u32 method, u32 rate, u32 channels, u32 third, GuestAddr out) {
        if (out == 0) return E_POINTER_;  // "[CreatePcm NULL out] -> 80004003"
        (void)m.write_ptr(out, 0);
        static constexpr MfGuid kSubs[] = {fourcc(0x1610), fourcc(0x1610), fourcc(0x55), fourcc(0x1),
                                           fourcc(0x162),  fourcc(0x6c61), fourcc(0xf1ac)};
        std::vector<MfWinrtItem> items;
        auto add_common = [&] {
            items.push_back(guid_item(kMajorType, kMajorAudio));
            items.push_back(guid_item(kSubtype, kSubs[method]));
            if (channels != 0) items.push_back(u32_item(kNumChannels, channels));
            if (rate != 0) items.push_back(u32_item(kSamplesPerSecond, rate));
        };
        // rate x channels x bits in 32-bit checked arithmetic (PCM / ALAC /
        // FLAC): an overflow fails the call ("Pcm 48000 1 4294967295 -> 80070216").
        auto lossless_bytes = [&](u32& bytes) -> bool {
            const u64 rc = u64{rate} * channels;
            if (rc > 0xFFFFFFFFull) return false;
            const u64 rcb = rc * third;
            if (rcb > 0xFFFFFFFFull) return false;
            bytes = static_cast<u32>(rcb / 8);
            return true;
        };
        switch (method) {
            case 0: case 1: {  // AAC (raw / ADTS): HEAACWAVEINFO + AudioSpecificConfig
                add_common();
                const u32 payload = method;
                items.push_back(u32_item(kBlockAlignment, 1));
                items.push_back(u32_item(kAacProfileLevel, 0xFE));
                items.push_back(u32_item(kAacPayloadType, payload));
                items.push_back(u32_item(kBitsPerSample, 16));
                if (third != 0) items.push_back(u32_item(kAvgBytesPerSecond, third / 8));
                // wPayloadType, wAudioProfileLevelIndication 0xFE, wStructType,
                // wReserved1, dwReserved2; then AAC LC (object type 2), the
                // sampling-frequency index (or 0xF and the 24-bit rate, as
                // Windows packs it) and the channel configuration.
                std::vector<u8> ud = {static_cast<u8>(payload), 0, 0xFE, 0, 0, 0, 0, 0, 0, 0, 0, 0};
                static constexpr u32 kRates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                                 22050, 16000, 12000, 11025, 8000,  7350};
                const u32 cc = channels & 0xF;
                const auto* it = std::find(std::begin(kRates), std::end(kRates), rate);
                if (it != std::end(kRates)) {
                    const u32 v = (2u << 11) | (static_cast<u32>(it - std::begin(kRates)) << 7) | (cc << 3);
                    ud.push_back(static_cast<u8>(v >> 8));
                    ud.push_back(static_cast<u8>(v));
                } else {
                    ud.push_back(0x17);
                    ud.push_back(static_cast<u8>(rate >> 16));
                    ud.push_back(static_cast<u8>(rate >> 8));
                    ud.push_back(static_cast<u8>(rate));
                    ud.push_back(static_cast<u8>(0x80 | (cc << 3)));
                }
                items.push_back(bytes_item(kUserData, std::move(ud)));
                break;
            }
            case 2: {  // MP3: MPEGLAYER3WAVEFORMAT's extra bytes
                add_common();
                if (third != 0) items.push_back(u32_item(kAvgBytesPerSecond, third / 8));
                const u32 block = mp3_block_size(rate, third);
                if (block <= 0xFFFF) {
                    // wID MPEGLAYER3_ID_MPEG 1, fdwFlags 0, nBlockSize, nFramesPerBlock 1, nCodecDelay 0.
                    items.push_back(bytes_item(kUserData, {1, 0, 0, 0, 0, 0, static_cast<u8>(block),
                                                           static_cast<u8>(block >> 8), 1, 0, 0, 0}));
                }
                break;
            }
            case 3: {  // PCM
                u32 bytes = 0;
                if (rate != 0 && !lossless_bytes(bytes)) return E_ARITHMETIC_OVERFLOW_;
                add_common();
                items.push_back(u32_item(kAllIndependent, 1));
                // The sample size before the mask ("[CreatePcm 8000 1 24] [5] CHANNEL_MASK [6] BITS").
                if (third != 0) items.push_back(u32_item(kBitsPerSample, third));
                if (channels == 1) items.push_back(u32_item(kChannelMask, 0x4));  // SPEAKER_FRONT_CENTER
                if (channels == 2) items.push_back(u32_item(kChannelMask, 0x3));  // FRONT_LEFT | FRONT_RIGHT
                if (channels != 0 && third != 0) {
                    items.push_back(u32_item(kBlockAlignment, (channels * third) / 8));
                    if (rate != 0) items.push_back(u32_item(kAvgBytesPerSecond, bytes));
                }
                break;
            }
            case 4:  // WMA 9
                add_common();
                items.push_back(u32_item(kBitsPerSample, 16));
                if (third != 0) items.push_back(u32_item(kAvgBytesPerSecond, third / 8));
                break;
            default: {  // ALAC / FLAC
                u32 bytes = 0;
                if (rate != 0 && !lossless_bytes(bytes)) return E_ARITHMETIC_OVERFLOW_;
                add_common();
                if (third != 0) items.push_back(u32_item(kBitsPerSample, third));
                if (rate != 0 && channels != 0 && third != 0) items.push_back(u32_item(kAvgBytesPerSecond, bytes));
                break;
            }
        }
        return make(m, MfWinrtClass::Audio, std::move(items), MfIface::AudioEncodingProperties, out);
    }

    /// MPEGLAYER3WAVEFORMAT.nBlockSize (mf_m7_winrt_eighth_probe): one frame
    /// of a Layer III bitrate of the rate's MPEG version (1 at 32 kHz and
    /// above, 144 x bitrate / rate; else 2 / 2.5, 72 x bitrate / rate), and
    /// 1 for any other bitrate or a zero rate. Windows' MPEG-2 table also
    /// holds 18 and 20 kbit/s (288 and 144 x bitrate / rate, rounded down
    /// to 4 below 16 kHz and to 2 above). Above 0xFFFF: no extra bytes.
    static u32 mp3_block_size(u32 rate, u32 bitrate) {
        if (rate == 0 || bitrate % 1000 != 0) return 1;
        const u32 k = bitrate / 1000;
        static constexpr u32 kMpeg1[] = {32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
        static constexpr u32 kMpeg2[] = {8, 16, 18, 20, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
        if (rate >= 32000) {
            if (std::find(std::begin(kMpeg1), std::end(kMpeg1), k) == std::end(kMpeg1)) return 1;
            return static_cast<u32>(u64{144} * bitrate / rate);
        }
        if (std::find(std::begin(kMpeg2), std::end(kMpeg2), k) == std::end(kMpeg2)) return 1;
        const u64 coef = k == 18 ? 288 : k == 20 ? 144 : 72;
        u32 v = static_cast<u32>(coef * bitrate / rate);
        if (k == 18 || k == 20) v -= v % (rate < 16000 ? 4u : 2u);
        return v;
    }

    // CreateJpeg / Png / JpegXR / Uncompressed / Bmp / Heif:
    // "{23e5cad8-...} u32 1, MAJOR Image, SUBTYPE".
    u32 image(Marshaler& m, const MfGuid& sub, GuestAddr out) {
        if (out == 0) return E_POINTER_;  // "[CreateJpeg NULL out] -> 80004003"
        (void)m.write_ptr(out, 0);
        return make(m, MfWinrtClass::Image,
                    {u32_item(kStaticItem, 1), guid_item(kMajorType, kMajorImage), guid_item(kSubtype, sub)},
                    MfIface::ImageEncodingProperties, out);
    }

    // CreatePgs / Srt / Ssa / VobSub: MAJOR Binary, SUBTYPE and the format
    // user data ("[CreateSsa 5] ... u8[5]"; "0 NULL" and "5 NULL" ->
    // E_INVALIDARG; "0 data": none).
    u32 timed(Marshaler& m, const MfGuid& sub, u32 len, GuestAddr data, bool with_data, GuestAddr out) {
        if (out == 0) return E_POINTER_;  // "[CreatePgs NULL out] -> 80004003"
        (void)m.write_ptr(out, 0);
        std::vector<MfWinrtItem> items{guid_item(kMajorType, kMajorBinary), guid_item(kSubtype, sub)};
        if (with_data) {
            if (data == 0) return E_INVALIDARG_;
            if (len != 0) {
                std::vector<u8> b(len);
                if (m.memory().read_bytes(data, b.data(), len).is_err()) return E_POINTER_;
                items.insert(items.begin() + 1, bytes_item(kUserData, std::move(b)));
            }
        }
        return make(m, MfWinrtClass::Timed, std::move(items), MfIface::MediaEncodingProperties, out);
    }

    template <usize N>
    u32 subtype(Marshaler& m, u32 slot, const std::u16string_view (&names)[N]) {
        if (slot < 6 || slot >= 6 + N) return E_NOTIMPL_;
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_POINTER_;
        GuestAddr hs = 0;
        const std::u16string_view t = names[slot - 6];
        if (!m_rt.services.create_hstring) {
            (void)m.write_ptr(out, 0);
            return E_NOTIMPL_;
        }
        const u32 hr = m_rt.services.create_hstring(m, t, hs);
        if (failed(hr)) {
            (void)m.write_ptr(out, 0);
            return hr;
        }
        return m.write_ptr(out, hs).is_ok() ? S_OK_ : E_POINTER_;
    }

    u32 profile(Marshaler& m, u32 slot, usize count, bool h264) {
        if (slot < 6 || slot >= 6 + count) return E_NOTIMPL_;
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_POINTER_;
        const i32 v = h264 ? kH264Ids[slot - 6] : static_cast<i32>(slot - 5);
        return m.write_u32(out, static_cast<u32>(v)).is_ok() ? S_OK_ : E_POINTER_;
    }

    MfRuntime& m_rt;
    Cls m_cls;
};

}  // namespace

std::optional<u32> mf_get_media_properties_factory(MfPlatManager& mgr, Marshaler& m, std::u16string_view class_id,
                                                   GuestAddr riid, GuestAddr out) {
    usize index = static_cast<usize>(Cls::Count);
    for (usize i = 0; i < static_cast<usize>(Cls::Count); ++i)
        if (info(static_cast<Cls>(i)).name == class_id) index = i;
    if (index == static_cast<usize>(Cls::Count)) return std::nullopt;
    if (out == 0) return E_POINTER_;
    (void)m.write_ptr(out, 0);
    MfRuntime& rt = mgr.runtime();
    GuestAddr cell = 0;
    {
        std::lock_guard<std::mutex> lock(rt.winrt_factory_mutex);
        GuestAddr& cached = rt.winrt_factories[index];
        if (cached != 0) {
            // Alive and still this class's factory: the same object.
            auto f = rt.table.find_as<MfWinrtFactory>(cached);
            if (f && f->cls() == static_cast<Cls>(index) && f->refs.load() > 0) cell = cached;
        }
        if (cell == 0) {
            cell = rt.table.create(m, std::make_shared<MfWinrtFactory>(rt, static_cast<Cls>(index)),
                                   MfIface::ActivationFactory);
            if (cell == 0) return E_OUTOFMEMORY_;
            cached = cell;
        } else {
            (void)rt.table.add_ref(cell);
        }
    }
    // The interface asked for (RoGetActivationFactory's riid): "IAgileObject
    // -> 80004002 null", the class's statics, IActivationFactory.
    const u32 hr = rt.query(m, cell, riid, out);
    (void)rt.release(m, cell);
    return hr;
}

}  // namespace vitreo::winapi::mfplat
