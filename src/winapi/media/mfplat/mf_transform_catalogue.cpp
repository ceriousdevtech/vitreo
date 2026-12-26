// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_transform_catalogue.hpp"

#include <algorithm>

#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_transform_registry.hpp"
#include "vitreo/hresult.hpp"

namespace vitreo::winapi::inline mfplat {

using namespace mft;

namespace {

/// A media-type GUID on the FourCC / WAVE_FORMAT base (mfapi.h
/// DEFINE_MEDIATYPE_GUID), for the recorded subtypes without an SDK name
/// ("fourcc-P208", "base-tag-255").
constexpr MfGuid base_guid(u32 data1) {
    return mf_guid(data1, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
}
constexpr u32 fcc(char a, char b, char c, char d) {
    return static_cast<u32>(static_cast<u8>(a)) | static_cast<u32>(static_cast<u8>(b)) << 8 |
           static_cast<u32>(static_cast<u8>(c)) << 16 | static_cast<u32>(static_cast<u8>(d)) << 24;
}
/// The recorded "{000000NN-524f-11ce-9f53-0020af0ba770}" subtypes of the
/// colour converter (Data1 = the D3DFMT value, on that GUID base).
constexpr MfGuid rgb_base_guid(u32 data1) {
    return mf_guid(data1, 0x524f, 0x11ce, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
}

std::vector<MftTypeInfo> video(std::initializer_list<MfGuid> subs) {
    std::vector<MftTypeInfo> v;
    for (const auto& s : subs) v.push_back({MFMediaType_Video, s});
    return v;
}
std::vector<MftTypeInfo> audio(std::initializer_list<MfGuid> subs) {
    std::vector<MftTypeInfo> v;
    for (const auto& s : subs) v.push_back({MFMediaType_Audio, s});
    return v;
}

} // namespace

const std::vector<MftCatalogueEntry>& mft_catalogue() {
    static const std::vector<MftCatalogueEntry> k = [] {
        std::vector<MftCatalogueEntry> c;
        // mf_video_mft_probe: "video MFVideoFormat_H264 act 0 in 0..1 / out 0..4", category
        // "attrs MF_TRANSFORM_CATEGORY_Attribute -> 00000000 guid=MFT_CATEGORY_VIDEO_DECODER";
        // mf_m2_registry_probe: "schema view64 Preferred[MFVideoFormat_H264]: CLSID_CMSH264DecoderMFT".
        c.push_back({MftSource::Persistent, MFT_CATEGORY_VIDEO_DECODER, CLSID_CMSH264DecoderMFT,
                     u"Vitreo H.264 Video Decoder MFT", kMftEnumSync,
                     video({MFVideoFormat_H264, MFVideoFormat_H264_ES}),
                     video({MFVideoFormat_NV12, MFVideoFormat_YV12, MFVideoFormat_IYUV, MFVideoFormat_I420,
                            MFVideoFormat_YUY2}),
                     {MFVideoFormat_H264, MFVideoFormat_H264_ES},
                     "mf_video_mft_probe Enumeration video: video MFVideoFormat_H264 act 0"});
        // mf_video_mft_probe: "video MFVideoFormat_HEVC act 0 clsid -> 00000000 GUID_NULL",
        // "in 0..1 / out 0..6"; mf_m2_registry_probe: "CLSID_MSH265DecoderMFT key: present=0",
        // "Preferred[MFVideoFormat_HEVC]: absent".
        c.push_back({MftSource::Packaged, MFT_CATEGORY_VIDEO_DECODER, std::nullopt, u"Vitreo HEVC Video Decoder MFT",
                     kMftEnumSync, video({MFVideoFormat_HEVC, MFVideoFormat_HEVC_ES}),
                     video({MFVideoFormat_NV12, MFVideoFormat_IYUV, MFVideoFormat_420O, MFVideoFormat_P010,
                            MFVideoFormat_AYUV, MFVideoFormat_YUY2, MFVideoFormat_Y210}),
                     {},
                     "mf_video_mft_probe Enumeration video: video MFVideoFormat_HEVC act 0"});
        // mf_audio_mft_probe: "audio MFAudioFormat_AAC act 0 in 0..2 / out 0..1" (in 1 is
        // "base-tag-255": WAVE_FORMAT 0xFF on the media-type base); Preferred AAC and ADTS.
        c.push_back({MftSource::Persistent, MFT_CATEGORY_AUDIO_DECODER, CLSID_MSAACDecMFT,
                     u"Vitreo AAC Audio Decoder MFT", kMftEnumSync,
                     audio({MFAudioFormat_AAC, base_guid(0xFF), MFAudioFormat_ADTS}),
                     audio({MFAudioFormat_Float, MFAudioFormat_PCM}), {MFAudioFormat_AAC, MFAudioFormat_ADTS},
                     "mf_audio_mft_probe Enumeration audio: audio MFAudioFormat_AAC act 0"});
        // mf_audio_mft_probe: "audio MFAudioFormat_MP3 act 0 in 0 / out 0"; Preferred MP3.
        c.push_back({MftSource::Persistent, MFT_CATEGORY_AUDIO_DECODER, CLSID_CMP3DecMediaObject,
                     u"Vitreo MP3 Decoder MFT", kMftEnumSync, audio({MFAudioFormat_MP3}), audio({MFAudioFormat_PCM}),
                     {MFAudioFormat_MP3}, "mf_audio_mft_probe Enumeration audio: audio MFAudioFormat_MP3 act 0"});
        // mf_m2_registry_probe: "catalogue audio MPEG CLSID_CMSMPEGAudDecMFT in 0 / out 0..1"
        // (the probe's name table prints MFAudioFormat_MPEG, Data1 0x50, as MFVideoFormat_D16).
        // No Dolby / AC-3 subtype is listed, so nothing is removed.
        c.push_back({MftSource::Persistent, MFT_CATEGORY_AUDIO_DECODER, CLSID_CMSMPEGAudDecMFT,
                     u"Vitreo MPEG Audio Decoder MFT", kMftEnumSync, audio({MFAudioFormat_MPEG}),
                     audio({MFAudioFormat_Float, MFAudioFormat_PCM}), {MFAudioFormat_MPEG},
                     "mf_m2_registry_probe Catalogue types: catalogue audio MPEG CLSID_CMSMPEGAudDecMFT"});
        // mf_m2_registry_probe: "catalogue video processor CLSID_VideoProcessorMFT in 0..21 / out 0..20".
        c.push_back({MftSource::Persistent, MFT_CATEGORY_VIDEO_PROCESSOR, CLSID_VideoProcessorMFT,
                     u"Vitreo Video Processor MFT", kMftEnumSync,
                     video({MFVideoFormat_IYUV, MFVideoFormat_YV12, MFVideoFormat_NV12, MFVideoFormat_YUY2,
                            MFVideoFormat_ARGB32, MFVideoFormat_RGB32, MFVideoFormat_NV11, MFVideoFormat_AYUV,
                            MFVideoFormat_UYVY, base_guid(fcc('P', '2', '0', '8')), MFVideoFormat_RGB24,
                            MFVideoFormat_RGB555, MFVideoFormat_RGB565, MFVideoFormat_RGB8, MFVideoFormat_I420,
                            MFVideoFormat_Y216, base_guid(fcc('v', '4', '1', '0')), MFVideoFormat_Y41P,
                            MFVideoFormat_Y41T, MFVideoFormat_Y42T, MFVideoFormat_YVYU, MFVideoFormat_420O}),
                     video({MFVideoFormat_IYUV, MFVideoFormat_YV12, MFVideoFormat_NV12, MFVideoFormat_YUY2,
                            MFVideoFormat_ARGB32, MFVideoFormat_RGB32, MFVideoFormat_NV11, MFVideoFormat_AYUV,
                            MFVideoFormat_UYVY, base_guid(fcc('P', '2', '0', '8')), MFVideoFormat_RGB24,
                            MFVideoFormat_RGB555, MFVideoFormat_RGB565, MFVideoFormat_RGB8, MFVideoFormat_I420,
                            MFVideoFormat_Y216, base_guid(fcc('v', '4', '1', '0')), MFVideoFormat_Y41P,
                            MFVideoFormat_Y41T, MFVideoFormat_Y42T, MFVideoFormat_YVYU}),
                     {}, "mf_m2_registry_probe Catalogue types: catalogue video processor CLSID_VideoProcessorMFT"});
        // mf_m2_registry_probe: "catalogue video effect CLSID_CColorConvertDMO in 0..19 / out 0..15";
        // the category is MFT_CATEGORY_VIDEO_EFFECT ("Categories\MFT_CATEGORY_VIDEO_EFFECT\CLSID_CColorConvertDMO").
        c.push_back({MftSource::Persistent, MFT_CATEGORY_VIDEO_EFFECT, CLSID_CColorConvertDMO,
                     u"Vitreo Color Converter DSP", kMftEnumSync,
                     video({MFVideoFormat_YV12, MFVideoFormat_YUY2, MFVideoFormat_UYVY, MFVideoFormat_AYUV,
                            MFVideoFormat_NV12, rgb_base_guid(0x16), rgb_base_guid(0x17), MFVideoFormat_I420,
                            MFVideoFormat_IYUV, MFVideoFormat_YVYU, rgb_base_guid(0x14), rgb_base_guid(0x18),
                            rgb_base_guid(0x29), base_guid(fcc('V', '2', '1', '6')), base_guid(fcc('V', '4', '1', '0')),
                            MFVideoFormat_NV11, MFVideoFormat_Y41P, MFVideoFormat_Y41T, MFVideoFormat_Y42T,
                            base_guid(fcc('Y', 'V', 'U', '9'))}),
                     video({MFVideoFormat_YV12, MFVideoFormat_YUY2, MFVideoFormat_UYVY, MFVideoFormat_AYUV,
                            MFVideoFormat_NV12, rgb_base_guid(0x16), rgb_base_guid(0x17), MFVideoFormat_I420,
                            MFVideoFormat_IYUV, MFVideoFormat_YVYU, rgb_base_guid(0x14), rgb_base_guid(0x18),
                            rgb_base_guid(0x29), base_guid(fcc('V', '2', '1', '6')), base_guid(fcc('V', '4', '1', '0')),
                            MFVideoFormat_NV11}),
                     {}, "mf_m2_registry_probe Catalogue types: catalogue video effect CLSID_CColorConvertDMO"});
        // mf_m2_registry_probe: "catalogue audio effect CLSID_CResamplerMediaObject in 0..1 / out 0..1".
        c.push_back({MftSource::Persistent, MFT_CATEGORY_AUDIO_EFFECT, CLSID_CResamplerMediaObject,
                     u"Vitreo Resampler DSP", kMftEnumSync, audio({MFAudioFormat_PCM, MFAudioFormat_Float}),
                     audio({MFAudioFormat_PCM, MFAudioFormat_Float}), {},
                     "mf_m2_registry_probe Catalogue types: catalogue audio effect CLSID_CResamplerMediaObject"});
        return c;
    }();
    return k;
}

MftRegistration mft_catalogue_registration(const MftCatalogueEntry& e) {
    MftRegistration r;
    r.source = e.source;
    r.category = e.category;
    r.clsid = e.clsid;
    r.name = e.name;
    // Recorded "MF_TRANSFORM_FLAGS_Attribute -> u32=1" for every in-box entry,
    // while the in-box registry keys carry no MFTFlags ("MFTFlags: REG_DWORD=5"
    // of 57 keys): the built-ins are registered with flags 0, read as SYNCMFT.
    r.flags = 0;
    r.inputs = e.inputs;
    r.outputs = e.outputs;
    return r;
}

u32 seed_inbox_transforms(MfRegistry& reg) {
    for (bool wow32 : {false, true}) {
        for (const auto& e : mft_catalogue()) {
            if (e.source != MftSource::Persistent || !e.clsid) continue;
            // Seeded at every process start: an entry that is there stays, so
            // another process enumerating meanwhile never misses it.
            const MftRegistration r = mft_catalogue_registration(e);
            if (!MfTransformRegistry::persistent_is_current(reg, r, wow32)) {
                const u32 hr = MfTransformRegistry::write_persistent(reg, r, wow32);
                if (hr != 0) return hr;
            }
            // Recorded "Preferred values: 66 REG_SZ=66", "name forms: braces=1",
            // "data forms: braces=1": braced subtype -> braced CLSID.
            for (const auto& sub : e.preferred_for) {
                const auto text = mft_guid_braced_text(*e.clsid);
                std::u16string data(text.begin(), text.end());
                const u32 err = reg.set(kMftPreferredKey, mft_guid_braced_text(sub),
                                        MfRegistry::Value{kRegSz, mf_reg_sz(data)}, wow32);
                if (err != 0) return hresult_from_win32(err);
            }
        }
    }
    return 0;
}

namespace {

/// An MfRegistry that starts empty and records every write (the seed run
/// against it yields exactly the seeded values and keys).
class CapturingMfRegistry final : public MfRegistry {
public:
    struct Write {
        std::wstring path, name;
        Value value;
        bool wow32;
    };
    std::vector<Write> writes;
    std::vector<std::pair<std::wstring, bool>> keys;

    std::vector<std::wstring> subkeys(std::wstring_view, bool) override { return {}; }
    std::vector<std::wstring> value_names(std::wstring_view, bool) override { return {}; }
    bool key_exists(std::wstring_view, bool) override { return false; }
    std::optional<Value> query(std::wstring_view, std::wstring_view, bool) override { return std::nullopt; }
    u32 set(std::wstring_view p, std::wstring_view n, const Value& v, bool wow32) override {
        writes.push_back({std::wstring(p), std::wstring(n), v, wow32});
        keys.emplace_back(std::wstring(p), wow32);
        return kErrorSuccess;
    }
    u32 delete_value(std::wstring_view, std::wstring_view, bool) override { return kErrorFileNotFound; }
    u32 create_key(std::wstring_view p, bool wow32) override {
        keys.emplace_back(std::wstring(p), wow32);
        return kErrorSuccess;
    }
    u32 delete_tree(std::wstring_view, bool) override { return kErrorFileNotFound; }
    std::vector<std::wstring> hive_subkeys(MfHive, std::wstring_view, bool) override { return {}; }
    std::vector<std::wstring> hive_value_names(MfHive, std::wstring_view, bool) override { return {}; }
};

}  // namespace

u32 unseed_inbox_transforms(MfRegistry& reg) {
    CapturingMfRegistry seeded;
    if (const u32 hr = seed_inbox_transforms(seeded); hr != 0) return hr;
    for (const auto& w : seeded.writes) {
        const auto have = reg.query(w.path, w.name, w.wow32);
        if (have && have->reg_type == w.value.reg_type && have->data == w.value.data)
            (void)reg.delete_value(w.path, w.name, w.wow32);
    }
    // Deepest keys first, so a parent the seed created empties after its
    // children (Categories\{cat}\{clsid}, then Categories\{cat}).
    auto keys = seeded.keys;
    std::sort(keys.begin(), keys.end(), [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
    for (const auto& [path, wow32] : keys) {
        if (reg.key_exists(path, wow32) && reg.value_names(path, wow32).empty() && reg.subkeys(path, wow32).empty())
            (void)reg.delete_tree(path, wow32);
    }
    return 0;
}

void mft_install_packaged(MfTransformRegistry& transforms) {
    for (const auto& e : mft_catalogue()) {
        if (e.source == MftSource::Packaged) transforms.add_packaged(mft_catalogue_registration(e));
    }
}

} // namespace vitreo::winapi::mfplat
