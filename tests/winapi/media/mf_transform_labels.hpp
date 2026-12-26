// Resolves the labels the recordings print for GUIDs (SDK constant names from
// mf_probe_common.h's tables, "fourcc-XXXX", "base-tag-N", braced GUIDs,
// GUID_NULL) to values, for tests that replay type lists and CLSID lists.
#pragma once

#include <gtest/gtest.h>

#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_transform_types.hpp"

#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace vitreo::winapi::mftest {

inline std::optional<MfGuid> guid_of_label(const std::string& label) {
    using namespace vitreo::winapi::mft;
    static const std::map<std::string, MfGuid> k = {
        {"MFT_CATEGORY_VIDEO_DECODER", MFT_CATEGORY_VIDEO_DECODER},
        {"MFT_CATEGORY_VIDEO_ENCODER", MFT_CATEGORY_VIDEO_ENCODER},
        {"MFT_CATEGORY_VIDEO_EFFECT", MFT_CATEGORY_VIDEO_EFFECT},
        {"MFT_CATEGORY_MULTIPLEXER", MFT_CATEGORY_MULTIPLEXER},
        {"MFT_CATEGORY_DEMULTIPLEXER", MFT_CATEGORY_DEMULTIPLEXER},
        {"MFT_CATEGORY_AUDIO_DECODER", MFT_CATEGORY_AUDIO_DECODER},
        {"MFT_CATEGORY_AUDIO_ENCODER", MFT_CATEGORY_AUDIO_ENCODER},
        {"MFT_CATEGORY_AUDIO_EFFECT", MFT_CATEGORY_AUDIO_EFFECT},
        {"MFT_CATEGORY_VIDEO_PROCESSOR", MFT_CATEGORY_VIDEO_PROCESSOR},
        {"MFT_CATEGORY_OTHER", MFT_CATEGORY_OTHER},
        {"MFT_CATEGORY_ENCRYPTOR", MFT_CATEGORY_ENCRYPTOR},
        {"MFT_CATEGORY_VIDEO_RENDERER_EFFECT", MFT_CATEGORY_VIDEO_RENDERER_EFFECT},
        {"MFT_FRIENDLY_NAME_Attribute", MFT_FRIENDLY_NAME_Attribute},
        {"MFT_INPUT_TYPES_Attributes", MFT_INPUT_TYPES_Attributes},
        {"MFT_OUTPUT_TYPES_Attributes", MFT_OUTPUT_TYPES_Attributes},
        {"MFT_TRANSFORM_CLSID_Attribute", MFT_TRANSFORM_CLSID_Attribute},
        {"MF_TRANSFORM_FLAGS_Attribute", MF_TRANSFORM_FLAGS_Attribute},
        {"MF_TRANSFORM_CATEGORY_Attribute", MF_TRANSFORM_CATEGORY_Attribute},
        {"MFT_CODEC_MERIT_Attribute", MFT_CODEC_MERIT_Attribute},
        {"MFT_ENUM_HARDWARE_URL_Attribute", MFT_ENUM_HARDWARE_URL_Attribute},
        {"MFT_ENUM_HARDWARE_VENDOR_ID_Attribute", MFT_ENUM_HARDWARE_VENDOR_ID_Attribute},
        {"MFT_ENUM_ADAPTER_LUID", MFT_ENUM_ADAPTER_LUID},
        {"MFT_FIELDOFUSE_UNLOCK_Attribute", MFT_FIELDOFUSE_UNLOCK_Attribute},
        {"MFT_PROCESS_LOCAL_Attribute", MFT_PROCESS_LOCAL_Attribute},
        {"MF_TRANSFORM_ASYNC", MF_TRANSFORM_ASYNC},
        {"MF_TRANSFORM_ASYNC_UNLOCK", MF_TRANSFORM_ASYNC_UNLOCK},
        {"MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE", MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE},
        {"MF_EVENT_MFT_INPUT_STREAM_ID", MF_EVENT_MFT_INPUT_STREAM_ID},
        {"MF_EVENT_MFT_CONTEXT", MF_EVENT_MFT_CONTEXT},
        {"CLSID_CMSH264DecoderMFT", CLSID_CMSH264DecoderMFT},
        {"CLSID_MSH265DecoderMFT", CLSID_MSH265DecoderMFT},
        {"CLSID_MSAACDecMFT", CLSID_MSAACDecMFT},
        {"CLSID_CMP3DecMediaObject", CLSID_CMP3DecMediaObject},
        {"CLSID_CMSMPEGAudDecMFT", CLSID_CMSMPEGAudDecMFT},
        {"CLSID_VideoProcessorMFT", CLSID_VideoProcessorMFT},
        {"CLSID_CColorConvertDMO", CLSID_CColorConvertDMO},
        {"CLSID_CResamplerMediaObject", CLSID_CResamplerMediaObject},
        {"IID_IMFTransform", IID_IMFTransform},
        {"IID_IMFMediaEventGenerator", IID_IMFMediaEventGenerator},
        {"IID_IMFShutdown", IID_IMFShutdown},
        {"IID_IMFFieldOfUseMFTUnlock", IID_IMFFieldOfUseMFTUnlock},
        {"IID_IClassFactory", IID_IClassFactory},
        {"IID_IMFPluginControl", IID_IMFPluginControl},
        {"IID_IMFPluginControl2", IID_IMFPluginControl2},
        {"IID_IMFActivate", IID_IMFActivate},
        {"IID_IMFAsyncCallback", IID_IMFAsyncCallback},
        {"MFVideoFormat_H264", MFVideoFormat_H264},
        {"MFVideoFormat_H264_ES", MFVideoFormat_H264_ES},
        {"MFVideoFormat_HEVC", MFVideoFormat_HEVC},
        {"MFVideoFormat_HEVC_ES", MFVideoFormat_HEVC_ES},
        {"MFVideoFormat_NV12", MFVideoFormat_NV12},
        {"MFVideoFormat_YV12", MFVideoFormat_YV12},
        {"MFVideoFormat_IYUV", MFVideoFormat_IYUV},
        {"MFVideoFormat_I420", MFVideoFormat_I420},
        {"MFVideoFormat_YUY2", MFVideoFormat_YUY2},
        {"MFVideoFormat_420O", MFVideoFormat_420O},
        {"MFVideoFormat_P010", MFVideoFormat_P010},
        {"MFVideoFormat_AYUV", MFVideoFormat_AYUV},
        {"MFVideoFormat_Y210", MFVideoFormat_Y210},
        {"MFVideoFormat_ARGB32", MFVideoFormat_ARGB32},
        {"MFVideoFormat_RGB32", MFVideoFormat_RGB32},
        {"MFVideoFormat_NV11", MFVideoFormat_NV11},
        {"MFVideoFormat_UYVY", MFVideoFormat_UYVY},
        {"MFVideoFormat_RGB24", MFVideoFormat_RGB24},
        {"MFVideoFormat_RGB555", MFVideoFormat_RGB555},
        {"MFVideoFormat_RGB565", MFVideoFormat_RGB565},
        {"MFVideoFormat_RGB8", MFVideoFormat_RGB8},
        {"MFVideoFormat_Y216", MFVideoFormat_Y216},
        {"MFVideoFormat_v410", MFVideoFormat_v410},
        {"MFVideoFormat_Y41P", MFVideoFormat_Y41P},
        {"MFVideoFormat_Y41T", MFVideoFormat_Y41T},
        {"MFVideoFormat_Y42T", MFVideoFormat_Y42T},
        {"MFVideoFormat_YVYU", MFVideoFormat_YVYU},
        {"MFAudioFormat_AAC", MFAudioFormat_AAC},
        {"MFAudioFormat_ADTS", MFAudioFormat_ADTS},
        {"MFAudioFormat_MP3", MFAudioFormat_MP3},
        {"MFAudioFormat_MPEG", MFAudioFormat_MPEG},
        {"MFAudioFormat_PCM", MFAudioFormat_PCM},
        {"MFAudioFormat_Float", MFAudioFormat_Float},
        {"MFMediaType_Audio", MFMediaType_Audio},
        {"MFMediaType_Video", MFMediaType_Video},
        // The probes' name table prints Data1 0x50 on the media-type base
        // (MFAudioFormat_MPEG, D3DFMT_D16) as MFVideoFormat_D16.
        {"MFVideoFormat_D16", mf_guid(0x50, 0, 0x10, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71)},
        {"GUID_NULL", MfGuid{}},
    };
    if (auto it = k.find(label); it != k.end()) return it->second;
    if (label.rfind("fourcc-", 0) == 0 && label.size() == 11) {
        const u32 d = static_cast<u8>(label[7]) | static_cast<u8>(label[8]) << 8 | static_cast<u8>(label[9]) << 16 |
                      static_cast<u32>(static_cast<u8>(label[10])) << 24;
        return mf_guid(d, 0, 0x10, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71);
    }
    if (label.rfind("base-tag-", 0) == 0) {
        return mf_guid(static_cast<u32>(std::stoul(label.substr(9))), 0, 0x10, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71);
    }
    if (label.size() == 38 && label[0] == '{') {
        const std::wstring w(label.begin(), label.end());
        return mft_parse_guid_text(std::wstring_view(w));
    }
    return std::nullopt;
}

/// "MFMediaType_Video MFVideoFormat_H264" -> type info.
inline std::optional<MftTypeInfo> type_of_label(const std::string& text) {
    std::istringstream in(text);
    std::string a, b;
    in >> a >> b;
    auto ga = guid_of_label(a), gb = guid_of_label(b);
    if (!ga || !gb) return std::nullopt;
    return MftTypeInfo{*ga, *gb};
}

/// "[A,B*2,C]" -> {"A","B","B","C"}.
inline std::vector<std::string> expand_list(const std::string& bracketed) {
    std::vector<std::string> out;
    const usize a = bracketed.find('['), b = bracketed.rfind(']');
    if (a == std::string::npos || b == std::string::npos || b <= a + 1) return out;
    std::stringstream ss(bracketed.substr(a + 1, b - a - 1));
    std::string item;
    while (std::getline(ss, item, ',')) {
        const usize star = item.find('*');
        if (star == std::string::npos) { out.push_back(item); continue; }
        const int n = std::stoi(item.substr(star + 1));
        for (int i = 0; i < n; ++i) out.push_back(item.substr(0, star));
    }
    return out;
}

} // namespace vitreo::winapi::mftest
