// SPDX-License-Identifier: LGPL-2.1-only
//
// The Windows Runtime media properties. Contract and recordings: see
// mf_media_properties.hpp. Quoted rows are from
// tests/oracle_data/mf_m7_winrt_*probe64.expected (x86 identical).

#include "winapi/media/mfplat/mf_media_properties.hpp"

#include "winapi/common/guid_text.hpp"

#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_services.hpp"
#include "vitreo/case_fold.hpp"

#include <vitreo/hash.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 S_OK_ = 0;
constexpr u32 E_NOTIMPL_ = 0x80004001u;
constexpr u32 E_NOINTERFACE_ = 0x80004002u;
constexpr u32 E_POINTER_ = 0x80004003u;
constexpr u32 E_INVALIDARG_ = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_ = 0x8007000Eu;
constexpr u32 E_BOUNDS_ = 0x8000000Bu;          // winerror.h
constexpr u32 E_CHANGED_STATE_ = 0x8000000Cu;   // winerror.h
constexpr u32 TYPE_E_TYPEMISMATCH_ = 0x80028CA0u;
constexpr u32 DISP_E_OVERFLOW_ = 0x8002000Au;
constexpr u32 MF_E_ATTRIBUTENOTFOUND_ = 0xC00D36E6u;
constexpr u32 MF_E_INVALIDMEDIATYPE_ = 0xC00D36B4u;

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

constexpr MfGuid kIidIInspectable = mf_guid(0xaf86e2e0, 0xb12d, 0x4c6a, 0x9c, 0x5a, 0xd7, 0xaa, 0x65, 0x10, 0x1e, 0x90);
constexpr MfGuid kIidIAgileObject = mf_guid(0x94ea2b94, 0xe9cc, 0x49e0, 0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90);
// The undocumented interface the video object's GetIids lists ("[NV12] iids ... {d3fe4147-...}").
constexpr MfGuid kIidVideoInternal = mf_guid(0xd3fe4147, 0x978a, 0x4943, 0xa6, 0xc0, 0x80, 0x02, 0x18, 0x42, 0xea, 0xcd);
// IReference<T> / IReferenceArray<UInt8>: the parameterised ids Windows' boxes
// list ("[value u32] class Windows.Foundation.IReference`1<UInt32> iids 3 ... {513ef3af-...}").
constexpr MfGuid kIidRefUInt32 = mf_guid(0x513ef3af, 0xe784, 0x5325, 0xa9, 0x1e, 0x97, 0xc2, 0xb8, 0x11, 0x1c, 0xf3);
constexpr MfGuid kIidRefUInt64 = mf_guid(0x6755e376, 0x53bb, 0x568b, 0xa1, 0x1d, 0x17, 0x23, 0x98, 0x68, 0x30, 0x9e);
constexpr MfGuid kIidRefDouble = mf_guid(0x2f2d6c29, 0x5473, 0x5f3e, 0x92, 0xe7, 0x96, 0x57, 0x2b, 0xb9, 0x90, 0xe2);
constexpr MfGuid kIidRefGuid = mf_guid(0x7d50f649, 0x632c, 0x51f9, 0x84, 0x9a, 0xee, 0x49, 0x42, 0x89, 0x33, 0xea);
constexpr MfGuid kIidRefString = mf_guid(0xfd416dfb, 0x2a07, 0x52eb, 0xaa, 0xe3, 0xdf, 0xce, 0x14, 0x11, 0x6c, 0x05);
constexpr MfGuid kIidRefArrayUInt8 = mf_guid(0x2af22683, 0x3734, 0x56d0, 0xa6, 0x0e, 0x68, 0x8c, 0xc8, 0x5d, 0x16, 0x19);

// mfapi.h / mfidl.h keys.
constexpr MfGuid kMajorType = mf_guid(0x48eba18e, 0xf8c9, 0x4687, 0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f);
constexpr MfGuid kSubtype = mf_guid(0xf7e34c9a, 0x42e8, 0x4714, 0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5);
constexpr MfGuid kInterlaceMode = mf_guid(0xe2724bb8, 0xe676, 0x4806, 0xb4, 0xb2, 0xa8, 0xd6, 0xef, 0xb4, 0x4c, 0xcd);
constexpr MfGuid kFrameSize = mf_guid(0x1652c33d, 0xd6b2, 0x4012, 0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d);
constexpr MfGuid kFrameRate = mf_guid(0xc459a2e8, 0x3d2c, 0x4e44, 0xb1, 0x32, 0xfe, 0xe5, 0x15, 0x6c, 0x7b, 0xb0);
constexpr MfGuid kPixelAspectRatio = mf_guid(0xc6376a1e, 0x8d0a, 0x4027, 0xbe, 0x45, 0x6d, 0x9a, 0x0a, 0xd3, 0x9b, 0xb6);
constexpr MfGuid kAvgBitrate = mf_guid(0x20332624, 0xfb0d, 0x4d9e, 0xbd, 0x0d, 0xcb, 0xf6, 0x78, 0x6c, 0x10, 0x2e);
constexpr MfGuid kMpeg2Profile = mf_guid(0xad76a80b, 0x2d5c, 0x4e0b, 0xb3, 0x75, 0x64, 0xe5, 0x20, 0x13, 0x70, 0x36);
constexpr MfGuid kUserData = mf_guid(0xb6bc765f, 0x4c3b, 0x40a4, 0xbd, 0x51, 0x25, 0x35, 0xb6, 0x6f, 0xe0, 0x9d);
constexpr MfGuid kVideo3DFormat = mf_guid(0x5315d8a0, 0x87c5, 0x4697, 0xb7, 0x93, 0x66, 0x06, 0xc6, 0x7c, 0x04, 0x9b);
constexpr MfGuid kSphericalFormat = mf_guid(0x4a8fc407, 0x6ea1, 0x46c8, 0xb5, 0x67, 0x69, 0x71, 0xd4, 0xa1, 0x39, 0xc3);
constexpr MfGuid kNumChannels = mf_guid(0x37e48bf5, 0x645e, 0x4c5b, 0x89, 0xde, 0xad, 0xa9, 0xe2, 0x9b, 0x69, 0x6a);
constexpr MfGuid kSamplesPerSecond = mf_guid(0x5faeeae7, 0x0290, 0x4c31, 0x9e, 0x8a, 0xc5, 0x34, 0xf6, 0x8d, 0x9d, 0xba);
constexpr MfGuid kAvgBytesPerSecond = mf_guid(0x1aab75c8, 0xcfef, 0x451c, 0xab, 0x95, 0xac, 0x03, 0x4b, 0x8e, 0x17, 0x31);
constexpr MfGuid kBitsPerSample = mf_guid(0xf2deb57f, 0x40fa, 0x4764, 0xaa, 0x33, 0xed, 0x4f, 0x2d, 0x1f, 0xf6, 0x69);
constexpr MfGuid kBlockAlignment = mf_guid(0x322de230, 0x9eeb, 0x43bd, 0xab, 0x7a, 0xff, 0x41, 0x22, 0x51, 0x54, 0x1d);
constexpr MfGuid kChannelMask = mf_guid(0x55fb5765, 0x644a, 0x4caf, 0x84, 0x79, 0x93, 0x89, 0x83, 0xbb, 0x15, 0x88);
constexpr MfGuid kAudioPcm = mf_guid(0x00000001, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
constexpr MfGuid kAudioFloat = mf_guid(0x00000003, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
constexpr MfGuid kSpatialAudioDataPresent = mf_guid(0x6842f6e7, 0xd43e, 0x4ebb, 0x9c, 0x9c, 0xc9, 0x6f, 0x41, 0x78, 0x48, 0x63);
constexpr MfGuid kTranscodeContainerType = mf_guid(0x150ff23f, 0x4abc, 0x478b, 0xac, 0x4f, 0xe1, 0x91, 0x6f, 0xba, 0x1c, 0xca);

constexpr MfGuid kMajorVideo = mf_guid(0x73646976, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
constexpr MfGuid kMajorAudio = mf_guid(0x73647561, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
constexpr MfGuid kMajorImage = mf_guid(0x72178c23, 0xe45b, 0x11d5, 0xbc, 0x2a, 0x00, 0xb0, 0xd0, 0xf3, 0xf4, 0xab);
constexpr MfGuid kMajorBinary = mf_guid(0x72178c25, 0xe45b, 0x11d5, 0xbc, 0x2a, 0x00, 0xb0, 0xd0, 0xf3, 0xf4, 0xab);

// Keys MFCreateMediaTypeFromProperties narrows a Double to (mf_m7_winrt_third_probe
// "key ... | double 2.5 -> 00000000 vt 19 2" / "vt 21 0x2").
constexpr MfGuid kU32Keys[] = {
    mf_guid(0xc9173739, 0x5e56, 0x461c, 0xb7, 0x13, 0x46, 0xfb, 0x99, 0x5c, 0xb9, 0x5f),  // MF_MT_ALL_SAMPLES_INDEPENDENT
    mf_guid(0xb8ebefaf, 0xb718, 0x4e04, 0xb0, 0xa9, 0x11, 0x67, 0x75, 0xe3, 0x32, 0x1b),  // MF_MT_FIXED_SIZE_SAMPLES
    mf_guid(0x3afd0cee, 0x18f2, 0x4ba5, 0xa1, 0x10, 0x8b, 0xea, 0x50, 0x2e, 0x1f, 0x92),  // MF_MT_COMPRESSED
    mf_guid(0xdad3ab78, 0x1990, 0x408b, 0xbc, 0xe2, 0xeb, 0xa6, 0x73, 0xda, 0xcc, 0x10),  // MF_MT_SAMPLE_SIZE
    mf_guid(0x5315d8a0, 0x87c5, 0x4697, 0xb7, 0x93, 0x66, 0x06, 0xc6, 0x7c, 0x04, 0x9b),  // MF_MT_VIDEO_3D_FORMAT
    mf_guid(0xc380465d, 0x2271, 0x428c, 0x9b, 0x83, 0xec, 0xea, 0x3b, 0x4a, 0x85, 0xc1),  // MF_MT_VIDEO_ROTATION
    mf_guid(0x37e48bf5, 0x645e, 0x4c5b, 0x89, 0xde, 0xad, 0xa9, 0xe2, 0x9b, 0x69, 0x6a),  // MF_MT_AUDIO_NUM_CHANNELS
    mf_guid(0x5faeeae7, 0x0290, 0x4c31, 0x9e, 0x8a, 0xc5, 0x34, 0xf6, 0x8d, 0x9d, 0xba),  // MF_MT_AUDIO_SAMPLES_PER_SECOND
    mf_guid(0x1aab75c8, 0xcfef, 0x451c, 0xab, 0x95, 0xac, 0x03, 0x4b, 0x8e, 0x17, 0x31),  // MF_MT_AUDIO_AVG_BYTES_PER_SECOND
    mf_guid(0x322de230, 0x9eeb, 0x43bd, 0xab, 0x7a, 0xff, 0x41, 0x22, 0x51, 0x54, 0x1d),  // MF_MT_AUDIO_BLOCK_ALIGNMENT
    mf_guid(0xf2deb57f, 0x40fa, 0x4764, 0xaa, 0x33, 0xed, 0x4f, 0x2d, 0x1f, 0xf6, 0x69),  // MF_MT_AUDIO_BITS_PER_SAMPLE
    mf_guid(0xd9bf8d6a, 0x9530, 0x4b7c, 0x9d, 0xdf, 0xff, 0x6f, 0xd5, 0x8b, 0xbd, 0x06),  // MF_MT_AUDIO_VALID_BITS_PER_SAMPLE
    mf_guid(0xaab15aac, 0xe13a, 0x4995, 0x92, 0x22, 0x50, 0x1e, 0xa1, 0x5c, 0x68, 0x77),  // MF_MT_AUDIO_SAMPLES_PER_BLOCK
    mf_guid(0x55fb5765, 0x644a, 0x4caf, 0x84, 0x79, 0x93, 0x89, 0x83, 0xbb, 0x15, 0x88),  // MF_MT_AUDIO_CHANNEL_MASK
    mf_guid(0x9d62927d, 0x36be, 0x4cf2, 0xb5, 0xc4, 0xa3, 0x92, 0x6e, 0x3e, 0x87, 0x11),  // MF_MT_AUDIO_WMADRC_PEAKREF
    mf_guid(0x9d62927e, 0x36be, 0x4cf2, 0xb5, 0xc4, 0xa3, 0x92, 0x6e, 0x3e, 0x87, 0x11),  // MF_MT_AUDIO_WMADRC_PEAKTARGET
    mf_guid(0x9d62927f, 0x36be, 0x4cf2, 0xb5, 0xc4, 0xa3, 0x92, 0x6e, 0x3e, 0x87, 0x11),  // MF_MT_AUDIO_WMADRC_AVGREF
    mf_guid(0x9d629280, 0x36be, 0x4cf2, 0xb5, 0xc4, 0xa3, 0x92, 0x6e, 0x3e, 0x87, 0x11),  // MF_MT_AUDIO_WMADRC_AVGTARGET
    mf_guid(0xa901aaba, 0xe037, 0x458a, 0xbd, 0xf6, 0x54, 0x5b, 0xe2, 0x07, 0x40, 0x42),  // MF_MT_AUDIO_PREFER_WAVEFORMATEX
    mf_guid(0xbfbabe79, 0x7434, 0x4d1c, 0x94, 0xf0, 0x72, 0xa3, 0xb9, 0xe1, 0x71, 0x88),  // MF_MT_AAC_PAYLOAD_TYPE
    mf_guid(0x7632f0e6, 0x9538, 0x4d61, 0xac, 0xda, 0xea, 0x29, 0xc8, 0xc1, 0x44, 0x56),  // MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION
    mf_guid(0x8772f323, 0x355a, 0x4cc7, 0xbb, 0x78, 0x6d, 0x61, 0xa0, 0x48, 0xae, 0x82),  // MF_MT_DRM_FLAGS
    mf_guid(0x4d0e73e5, 0x80ea, 0x4354, 0xa9, 0xd0, 0x11, 0x76, 0xce, 0xb0, 0x28, 0xea),  // MF_MT_PAD_CONTROL_FLAGS
    mf_guid(0x68aca3cc, 0x22d0, 0x44e6, 0x85, 0xf8, 0x28, 0x16, 0x71, 0x97, 0xfa, 0x38),  // MF_MT_SOURCE_CONTENT_HINT
    mf_guid(0x65df2370, 0xc773, 0x4c33, 0xaa, 0x64, 0x84, 0x3e, 0x06, 0x8e, 0xfb, 0x0c),  // MF_MT_VIDEO_CHROMA_SITING
    mf_guid(0xe2724bb8, 0xe676, 0x4806, 0xb4, 0xb2, 0xa8, 0xd6, 0xef, 0xb4, 0x4c, 0xcd),  // MF_MT_INTERLACE_MODE
    mf_guid(0x5fb0fce9, 0xbe5c, 0x4935, 0xa8, 0x11, 0xec, 0x83, 0x8f, 0x8e, 0xed, 0x93),  // MF_MT_TRANSFER_FUNCTION
    mf_guid(0xdbfbe4d7, 0x0740, 0x4ee0, 0x81, 0x92, 0x85, 0x0a, 0xb0, 0xe2, 0x19, 0x35),  // MF_MT_VIDEO_PRIMARIES
    mf_guid(0x3e23d450, 0x2c75, 0x4d25, 0xa0, 0x0e, 0xb9, 0x16, 0x70, 0xd1, 0x23, 0x27),  // MF_MT_YUV_MATRIX
    mf_guid(0x53a0529c, 0x890b, 0x4216, 0x8b, 0xf9, 0x59, 0x93, 0x67, 0xad, 0x6d, 0x20),  // MF_MT_VIDEO_LIGHTING
    mf_guid(0xc21b8ee5, 0xb956, 0x4071, 0x8d, 0xaf, 0x32, 0x5e, 0xdf, 0x5c, 0xab, 0x11),  // MF_MT_VIDEO_NOMINAL_RANGE
    mf_guid(0x4b7f6bc3, 0x8b13, 0x40b2, 0xa9, 0x93, 0xab, 0xf6, 0x30, 0xb8, 0x20, 0x4e),  // MF_MT_PAN_SCAN_ENABLED
    mf_guid(0x20332624, 0xfb0d, 0x4d9e, 0xbd, 0x0d, 0xcb, 0xf6, 0x78, 0x6c, 0x10, 0x2e),  // MF_MT_AVG_BITRATE
    mf_guid(0x799cabd6, 0x3508, 0x4db4, 0xa3, 0xc7, 0x56, 0x9c, 0xd5, 0x33, 0xde, 0xb1),  // MF_MT_AVG_BIT_ERROR_RATE
    mf_guid(0xc16eb52b, 0x73a1, 0x476f, 0x8d, 0x62, 0x83, 0x9d, 0x6a, 0x02, 0x06, 0x52),  // MF_MT_MAX_KEYFRAME_SPACING
    mf_guid(0x644b4e48, 0x1e02, 0x4516, 0xb0, 0xeb, 0xc0, 0x1c, 0xa9, 0xd4, 0x9a, 0xc6),  // MF_MT_DEFAULT_STRIDE
    mf_guid(0xad76a80b, 0x2d5c, 0x4e0b, 0xb3, 0x75, 0x64, 0xe5, 0x20, 0x13, 0x70, 0x36),  // MF_MT_MPEG2_PROFILE / VIDEO_PROFILE
    mf_guid(0x96f66574, 0x11c5, 0x4015, 0x86, 0x66, 0xbf, 0xf5, 0x16, 0x43, 0x6d, 0xa7),  // MF_MT_MPEG2_LEVEL / VIDEO_LEVEL
    mf_guid(0x91f67885, 0x4333, 0x4280, 0x97, 0xcd, 0xbd, 0x5a, 0x6c, 0x03, 0xa0, 0x6e),  // MF_MT_MPEG_START_TIME_CODE
    mf_guid(0x31e3991d, 0xf701, 0x4b2f, 0xb4, 0x26, 0x8a, 0xe3, 0xbd, 0xa9, 0xe0, 0x4b),  // MF_MT_MPEG2_FLAGS
    mf_guid(0x84bd5d88, 0x0fb8, 0x4ac8, 0xbe, 0x4b, 0xa8, 0x84, 0x8b, 0xef, 0x98, 0xf3),  // MF_MT_DV_AAUX_SRC_PACK_0
    mf_guid(0xf731004e, 0x1dd1, 0x4515, 0xaa, 0xbe, 0xf0, 0xc0, 0x6a, 0xa5, 0x36, 0xac),  // MF_MT_DV_AAUX_CTRL_PACK_0
    mf_guid(0x720e6544, 0x0225, 0x4003, 0xa6, 0x51, 0x01, 0x96, 0x56, 0x3a, 0x95, 0x8e),  // MF_MT_DV_AAUX_SRC_PACK_1
    mf_guid(0xcd1f470d, 0x1f04, 0x4fe0, 0xbf, 0xb9, 0xd0, 0x7a, 0xe0, 0x38, 0x6a, 0xd8),  // MF_MT_DV_AAUX_CTRL_PACK_1
    mf_guid(0x41402d9d, 0x7b57, 0x43c6, 0xb1, 0x29, 0x2c, 0xb9, 0x97, 0xf1, 0x50, 0x09),  // MF_MT_DV_VAUX_SRC_PACK
    mf_guid(0x2f84e1c4, 0x0da1, 0x4788, 0x93, 0x8e, 0x0d, 0xfb, 0xfb, 0xb3, 0x4b, 0x48),  // MF_MT_DV_VAUX_CTRL_PACK
    mf_guid(0xed062cf4, 0xe34e, 0x4922, 0xbe, 0x99, 0x93, 0x40, 0x32, 0x13, 0x3d, 0x7c),  // MF_MT_IMAGE_LOSS_TOLERANT
    mf_guid(0x9aa7e155, 0xb64a, 0x4c1d, 0xa5, 0x00, 0x45, 0x5d, 0x60, 0x0b, 0x65, 0x60),  // MF_MT_MPEG4_CURRENT_SAMPLE_ENTRY
    mf_guid(0xd7be3fe0, 0x2bc7, 0x492d, 0xb8, 0x43, 0x61, 0xa1, 0x91, 0x9b, 0x70, 0xc3),  // MF_MT_ORIGINAL_4CC
    mf_guid(0x8cbbc843, 0x9fd9, 0x49c2, 0x88, 0x2f, 0xa7, 0x25, 0x86, 0xc4, 0x08, 0xad),  // MF_MT_ORIGINAL_WAVE_FORMAT_TAG
};
constexpr MfGuid kU64Keys[] = {
    kFrameSize, kFrameRate, kPixelAspectRatio,
    mf_guid(0xd2e7558c, 0xdc1f, 0x403f, 0x9a, 0x72, 0xd2, 0x8b, 0xb1, 0xeb, 0x3b, 0x5e),  // MF_MT_FRAME_RATE_RANGE_MIN
    mf_guid(0xe3371d41, 0xb4cf, 0x4a05, 0xbd, 0x4e, 0x20, 0xb8, 0x8b, 0xb2, 0xc4, 0xd6),  // MF_MT_FRAME_RATE_RANGE_MAX
};

template <usize N>
[[nodiscard]] bool in(const MfGuid (&set)[N], const MfGuid& g) {
    return std::find(std::begin(set), std::end(set), g) != std::end(set);
}

void unimplemented_once(const char* what) {
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat.dll!%s\n", what);
}

// ---- GUID text ------------------------------------------------------------------

[[nodiscard]] std::u16string guid_text(const MfGuid& g, bool upper, bool braces) {
    const GuidTextForm form = braces ? (upper ? GuidTextForm::BracedUpper : GuidTextForm::BracedLower)
                                     : (upper ? GuidTextForm::PlainUpper : GuidTextForm::PlainLower);
    const std::string text = format_guid_text(g, form);
    return std::u16string(text.begin(), text.end());
}

/// "8-4-4-4-12" hex, with both braces or none ("spelling
/// \"3231564E-...\" -> 00000000", "\"{3231564E-...} \" -> 80070057").
[[nodiscard]] std::optional<MfGuid> parse_guid(std::u16string_view s) {
    const auto bytes = parse_guid_braced_or_plain(s);
    if (!bytes) return std::nullopt;
    const auto& b = *bytes;
    MfGuid g;
    g.data1 = (u32{b[3]} << 24) | (u32{b[2]} << 16) | (u32{b[1]} << 8) | b[0];
    g.data2 = static_cast<u16>((b[5] << 8) | b[4]);
    g.data3 = static_cast<u16>((b[7] << 8) | b[6]);
    for (usize i = 0; i < 8; ++i) g.data4[i] = b[8 + i];
    return g;
}

// ---- subtype names (MediaEncodingSubtypes) --------------------------------------

enum class Kind : u8 { Video, Audio, Image, Container, Timed };

constexpr MfGuid fourcc(u32 f) { return mf_guid(f, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71); }

struct SubtypeName {
    const char* name;     ///< the MediaEncodingSubtypes static ("subtype 1.11 \"Argb32\"")
    const char* display;  ///< what get_Subtype returns for its GUID ("\"ARGB32\"")
    MfGuid guid;
};
// mf_m7_winrt_more_probe "subtype ..." rows, per object kind, in the statics'
// order (the first entry for a GUID names it: Bgra8 reads back "ARGB32").
constexpr SubtypeName kVideoNames[] = {
    {"Argb32", "ARGB32", fourcc(0x15)}, {"Bgra8", "ARGB32", fourcc(0x15)}, {"H263", "H263", fourcc(0x33363248)},
    {"H264", "H264", fourcc(0x34363248)},
    {"H264Es", "H264ES", mf_guid(0x3f40f4f0, 0x5622, 0x4ff8, 0xb6, 0xd8, 0xa1, 0x7a, 0x58, 0x4b, 0xee, 0x5e)},
    {"Hevc", "HEVC", fourcc(0x43564548)}, {"HevcEs", "HEVCES", fourcc(0x53564548)},
    {"Iyuv", "IYUV", fourcc(0x56555949)}, {"Mjpg", "MJPG", fourcc(0x47504a4d)}, {"Mpeg1", "MPEG1", fourcc(0x3147504d)},
    {"Mpeg2", "MPEG2", mf_guid(0xe06d8026, 0xdb46, 0x11cf, 0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea)},
    {"Nv12", "NV12", fourcc(0x3231564e)}, {"Rgb24", "RGB24", fourcc(0x14)}, {"Rgb32", "RGB32", fourcc(0x16)},
    {"Wmv3", "WMV3", fourcc(0x33564d57)}, {"Wvc1", "WVC1", fourcc(0x31435657)}, {"Yuy2", "YUY2", fourcc(0x32595559)},
    {"Yv12", "YV12", fourcc(0x32315659)}, {"Vp9", "VP9", fourcc(0x30395056)}, {"L8", "L8", fourcc(0x32)},
    {"L16", "L16", fourcc(0x51)}, {"D16", "D16", fourcc(0x50)}, {"P010", "P010", fourcc(0x30313050)},
    {"Av1", "AV1", fourcc(0x31305641)},
};
constexpr SubtypeName kAudioNames[] = {
    {"Aac", "AAC", fourcc(0x1610)}, {"AacAdts", "AACADTS", fourcc(0x1600)},
    {"Ac3", "AC3", mf_guid(0xe06d802c, 0xdb46, 0x11cf, 0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea)},
    {"AmrNb", "AMRNB", fourcc(0x7361)}, {"AmrWb", "AMRWB", fourcc(0x7362)},
    {"Eac3", "EAC3", mf_guid(0xa7fb87af, 0x2d02, 0x42fb, 0xa4, 0xd4, 0x05, 0xcd, 0x93, 0x84, 0x3b, 0xdd)},
    {"Float", "Float", fourcc(0x3)}, {"Mpeg", "MPEG", fourcc(0x50)}, {"Mp3", "MP3", fourcc(0x55)},
    {"Pcm", "PCM", fourcc(0x1)}, {"Wma8", "WMA8", fourcc(0x161)}, {"Wma9", "WMA9", fourcc(0x162)},
    {"Alac", "ALAC", fourcc(0x6c61)}, {"Flac", "FLAC", fourcc(0xf1ac)},
};
constexpr SubtypeName kImageNames[] = {
    {"Argb32", "ARGB32", fourcc(0x15)}, {"Bgra8", "ARGB32", fourcc(0x15)},
    {"Bmp", "BMP", mf_guid(0x0af1d87e, 0xfcfe, 0x4188, 0xbd, 0xeb, 0xa7, 0x90, 0x64, 0x71, 0xcb, 0xe3)},
    {"Gif", "GIF", mf_guid(0x1f8a5601, 0x7d4d, 0x4cbd, 0x9c, 0x82, 0x1b, 0xc8, 0xd4, 0xee, 0xb9, 0xa5)},
    {"Jpeg", "JPEG", mf_guid(0x19e4a5aa, 0x5662, 0x4fc5, 0xa0, 0xc0, 0x17, 0x58, 0x02, 0x8e, 0x10, 0x57)},
    {"JpegXr", "JPEGXR", mf_guid(0x57a37caa, 0x367a, 0x4540, 0x91, 0x6b, 0xf1, 0x83, 0xc5, 0x09, 0x3a, 0x4b)},
    {"Nv12", "NV12", fourcc(0x3231564e)},
    {"Png", "PNG", mf_guid(0x1b7cfaf4, 0x713f, 0x473c, 0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf)},
    {"Tiff", "TIFF", mf_guid(0x163bcc30, 0xe2e9, 0x4f0b, 0x96, 0x1d, 0xa3, 0xe9, 0xfd, 0xb7, 0x88, 0xa3)},
    {"P010", "P010", fourcc(0x30313050)},
    {"Heif", "HEIF", mf_guid(0xe1e62521, 0x6787, 0x405b, 0xa3, 0x39, 0x50, 0x07, 0x15, 0xb5, 0x76, 0x3f)},
};
// mf_m7_winrt_fourth_probe "container put ..." (MF_TRANSCODE_CONTAINERTYPE values).
constexpr SubtypeName kContainerNames[] = {
    {"Asf", "ASF", mf_guid(0x430f6f6e, 0xb6bf, 0x4fc1, 0xa0, 0xbd, 0x9e, 0xe4, 0x6e, 0xee, 0x2a, 0xfb)},
    {"Avi", "AVI", mf_guid(0x7edfe8af, 0x402f, 0x4d76, 0xa3, 0x3c, 0x61, 0x9f, 0xd1, 0x57, 0xd0, 0xf1)},
    {"Mpeg2", "MPEG2", mf_guid(0xbfc2dbf9, 0x7bb4, 0x4f8f, 0xaf, 0xde, 0xe1, 0x12, 0xc4, 0x4b, 0xa8, 0x82)},
    {"Mp3", "MP3", mf_guid(0xe438b912, 0x83f1, 0x4de6, 0x9e, 0x3a, 0x9f, 0xfb, 0xc6, 0xdd, 0x24, 0xd1)},
    {"Mpeg4", "MPEG4", mf_guid(0xdc6cd05d, 0xb9d0, 0x40ef, 0xbd, 0x35, 0xfa, 0x62, 0x2c, 0x1a, 0xb2, 0x8a)},
    {"Wave", "WAVE", mf_guid(0x64c3453c, 0x0f26, 0x4741, 0xbe, 0x63, 0x87, 0xbd, 0xf8, 0xbb, 0x93, 0x5b)},
    {"AacAdts", "AACADTS", mf_guid(0x132fd27d, 0x0f02, 0x43de, 0xa3, 0x01, 0x38, 0xfb, 0xbb, 0xb3, 0x83, 0x4e)},
    {"Flac", "FLAC", mf_guid(0x31344aa3, 0x05a9, 0x42b5, 0x90, 0x1b, 0x8e, 0x9d, 0x42, 0x57, 0xf7, 0x5e)},
};
// "timed put ..." rows.
constexpr SubtypeName kTimedNames[] = {
    {"Pgs", "PGS", mf_guid(0x71f40e4a, 0x1278, 0x4442, 0xb3, 0x0d, 0x39, 0xdd, 0x1d, 0x77, 0x22, 0xbc)},
    {"Srt", "SRT", mf_guid(0x5e467f2e, 0x77ca, 0x4ca5, 0x83, 0x91, 0xd1, 0x42, 0xed, 0x4b, 0x76, 0xc8)},
    {"Ssa", "SSA", mf_guid(0x57176a1b, 0x1a9e, 0x4eea, 0xab, 0xef, 0xc6, 0x17, 0x60, 0x19, 0x8a, 0xc4)},
    {"VobSub", "VobSub", mf_guid(0x6b8e40f4, 0x8d2c, 0x4ced, 0xad, 0x91, 0x59, 0x60, 0xe4, 0x5b, 0x44, 0x33)},
};

struct NameTable {
    const SubtypeName* begin;
    usize count;
};
[[nodiscard]] NameTable names_of(Kind k) {
    switch (k) {
        case Kind::Video: return {kVideoNames, std::size(kVideoNames)};
        case Kind::Audio: return {kAudioNames, std::size(kAudioNames)};
        case Kind::Image: return {kImageNames, std::size(kImageNames)};
        case Kind::Container: return {kContainerNames, std::size(kContainerNames)};
        default: return {kTimedNames, std::size(kTimedNames)};
    }
}
[[nodiscard]] std::optional<MfGuid> name_to_guid(Kind k, std::u16string_view name) {
    const NameTable t = names_of(k);
    for (usize i = 0; i < t.count; ++i)
        if (ascii_iequals(name, t.begin[i].name)) return t.begin[i].guid;
    return std::nullopt;
}
[[nodiscard]] const char* guid_to_name(Kind k, const MfGuid& g) {
    const NameTable t = names_of(k);
    for (usize i = 0; i < t.count; ++i)
        if (t.begin[i].guid == g) return t.begin[i].display;
    return nullptr;
}

// ---- guest helpers ----------------------------------------------------------------

/// A new HSTRING with @p text written to @p out.
u32 out_hstring(MfRuntime& rt, Marshaler& m, std::u16string_view text, GuestAddr out) {
    if (out == 0) return E_POINTER_;
    GuestAddr hs = 0;
    if (!text.empty()) {
        if (!rt.services.create_hstring) {
            unimplemented_once("Windows Runtime media properties: no HSTRING service");
            (void)m.write_ptr(out, 0);
            return E_NOTIMPL_;
        }
        const u32 hr = rt.services.create_hstring(m, text, hs);
        if (failed(hr)) {
            (void)m.write_ptr(out, 0);
            return hr;
        }
    }
    return m.write_ptr(out, hs).is_ok() ? S_OK_ : E_POINTER_;
}

[[nodiscard]] std::optional<std::u16string> read_hstring(MfRuntime& rt, Marshaler& m, GuestAddr hs) {
    if (hs == 0) return std::u16string{};
    if (!rt.services.read_hstring) return std::nullopt;
    return rt.services.read_hstring(m, hs);
}

/// IPropertyValue (slot @p slot) of the value @p v (any IInspectable),
/// called with @p outs after `this`: QueryInterface, call, Release.
u32 pv_call(MfRuntime& rt, Marshaler& m, GuestAddr v, u32 slot, std::initializer_list<u64> outs) {
    const GuestAddr t = rt.task_alloc(16 + 8);
    if (t == 0) return E_OUTOFMEMORY_;
    (void)MfAttributeStore::write_guid(m, t, MfObjectTable::iid(MfIface::PropertyValue));
    (void)m.write_ptr(t + 16, 0);
    u32 hr = rt.query(m, v, t, t + 16);
    const GuestAddr pv = static_cast<GuestAddr>(m.read_ptr(t + 16).value_or(0));
    rt.task_free(t);
    if (failed(hr) || pv == 0) return failed(hr) ? hr : E_NOINTERFACE_;
    u64 args[4] = {pv, 0, 0, 0};
    usize n = 1;
    for (u64 o : outs) args[n++] = o;
    hr = rt.call(m, pv, slot, args, n);
    (void)rt.release(m, pv);
    return hr;
}

// IPropertyValue slots (windows.foundation.h C vtable).
constexpr u32 kPvGetType = 6, kPvGetInt32 = 11, kPvGetUInt32 = 12, kPvGetInt64 = 13,
              kPvGetUInt64 = 14, kPvGetDouble = 16, kPvGetString = 19, kPvGetGuid = 20, kPvGetTimeSpan = 22,
              kPvGetUInt8Array = 26;
// Windows.Foundation.PropertyType.
constexpr u32 kPtInt32 = 4, kPtUInt32 = 5, kPtInt64 = 6, kPtUInt64 = 7, kPtDouble = 9, kPtString = 12,
              kPtTimeSpan = 15, kPtGuid = 16, kPtUInt8Array = 1025;

/// A scalar of a guest value read through IPropertyValue into task memory.
template <class T>
u32 pv_scalar(MfRuntime& rt, Marshaler& m, GuestAddr v, u32 slot, T& out) {
    const GuestAddr t = rt.task_alloc(16);
    if (t == 0) return E_OUTOFMEMORY_;
    (void)m.write_u64(t, 0);
    (void)m.write_u64(t + 8, 0);
    const u32 hr = pv_call(rt, m, v, slot, {t});
    if (!failed(hr)) {
        auto r = m.read_struct<T>(t);
        if (r.is_ok()) out = r.value();
    }
    rt.task_free(t);
    return hr;
}

// ---- the property set's hash table ---------------------------------------------

[[nodiscard]] u32 fnv1a(const MfGuid& g) {
    u8 b[16];
    std::memcpy(b, &g.data1, 4);
    std::memcpy(b + 4, &g.data2, 2);
    std::memcpy(b + 6, &g.data3, 2);
    std::memcpy(b + 8, g.data4.data(), 8);
    return fnv1a32_bytes(b, sizeof b);
}
// Bin counts: the recorded 17, 53 and 163 and the primes between them and above.
constexpr u32 kPrimes[] = {17,    23,    29,    37,    41,    53,    67,     83,     103,    131,    163,
                           211,   257,   331,   409,   521,   647,   821,    1031,   1291,   1627,   2053,
                           2591,  3251,  4099,  5167,  6521,  8209,  10331,  13007,  16411,  20663,  26017,
                           32771, 41299, 52021, 65537, 82571, 104033, 131101, 165161, 208067, 262147};
[[nodiscard]] u32 pick_bins(usize n) {
    const auto want = static_cast<usize>(static_cast<double>(n) / 0.75);
    for (u32 p : kPrimes)
        if (p > want) return p;
    return kPrimes[std::size(kPrimes) - 1];
}

// ---- objects ----------------------------------------------------------------------

class MfWinrtObject : public MfObject, public std::enable_shared_from_this<MfWinrtObject> {
public:
    MfWinrtObject(MfRuntime& rt, MfIface primary) : m_rt(rt), m_primary(primary) {}
    [[nodiscard]] bool answers_marshal() const override { return true; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const final {
        if (iid == kIidIInspectable) return m_primary;
        if (iid == kIidIAgileObject) return MfIface::Unknown;
        if (iid == MfObjectTable::iid(MfIface::WeakReferenceSource)) return MfIface::WeakReferenceSource;
        return query_own(iid);
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) final {
        if (iface == MfIface::WeakReferenceSource) return slot == 3 ? weak_reference(m, m.arg_ptr(1)) : E_NOTIMPL_;
        if (iface == MfIface::Unknown) return E_NOTIMPL_;
        switch (slot) {
            case 3: return get_iids(m, m.arg_ptr(1), m.arg_ptr(2));
            case 4: return out_hstring(m_rt, m, runtime_class(), m.arg_ptr(1));
            case 5:  // GetTrustLevel: "trust 00000000 0" (BaseTrust)
                if (m.arg_ptr(1) == 0) return E_POINTER_;
                return m.write_u32(m.arg_ptr(1), 0).is_ok() ? S_OK_ : E_POINTER_;
            default: return call_own(iface, slot, m);
        }
    }
    [[nodiscard]] MfRuntime& rt() const { return m_rt; }

protected:
    [[nodiscard]] virtual std::optional<MfIface> query_own(const MfGuid& iid) const = 0;
    [[nodiscard]] virtual u64 call_own(MfIface iface, u32 slot, Marshaler& m) = 0;
    [[nodiscard]] virtual std::u16string_view runtime_class() const = 0;
    [[nodiscard]] virtual std::vector<MfGuid> iids() const = 0;

    MfRuntime& m_rt;
    MfIface m_primary;

private:
    u32 get_iids(Marshaler& m, GuestAddr count, GuestAddr out) {
        if (count == 0 || out == 0) return E_POINTER_;
        const std::vector<MfGuid> ids = iids();
        const GuestAddr arr = m_rt.task_alloc(16 * ids.size());
        if (arr == 0) return E_OUTOFMEMORY_;
        for (usize i = 0; i < ids.size(); ++i) (void)MfAttributeStore::write_guid(m, arr + 16 * i, ids[i]);
        (void)m.write_u32(count, static_cast<u32>(ids.size()));
        return m.write_ptr(out, arr).is_ok() ? S_OK_ : E_POINTER_;
    }
    u32 weak_reference(Marshaler& m, GuestAddr out);
};

/// IWeakReference (weakreference.h): "Resolve alive -> 00000000 set",
/// "Resolve dead -> 00000000 null".
class MfWinrtWeakRef final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::WeakReference;
    MfWinrtWeakRef(MfRuntime& rt, std::weak_ptr<MfObject> target) : m_rt(rt), m_target(std::move(target)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        if (iid == MfObjectTable::iid(MfIface::WeakReference)) return MfIface::WeakReference;
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface, u32 slot, Marshaler& m) override {
        if (slot != 3) return E_NOTIMPL_;
        const GuestAddr riid = m.arg_ptr(1), out = m.arg_ptr(2);
        if (out == 0) return E_POINTER_;
        (void)m.write_ptr(out, 0);
        auto t = m_target.lock();
        if (!t || t->refs.load() == 0) return S_OK_;
        const GuestAddr cell = m_rt.table.primary_cell(*t);
        if (cell == 0) return S_OK_;
        return m_rt.query(m, cell, riid, out);
    }

private:
    MfRuntime& m_rt;
    std::weak_ptr<MfObject> m_target;
};

u32 MfWinrtObject::weak_reference(Marshaler& m, GuestAddr out) {
    if (out == 0) return E_POINTER_;
    auto w = std::make_shared<MfWinrtWeakRef>(m_rt, std::weak_ptr<MfObject>(shared_from_this()));
    const GuestAddr cell = m_rt.table.create(m, w, MfIface::WeakReference);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_;
    }
    return m.write_ptr(out, cell).is_ok() ? S_OK_ : E_POINTER_;
}

// ---- value boxes ------------------------------------------------------------------

struct BoxValue {
    enum class T : u8 { UInt32, UInt64, Double, Guid, String, Bytes } type{T::UInt32};
    u64 u{0};
    double d{0.0};
    MfGuid g{};
    std::u16string s;
    std::vector<u8> bytes;
};

/// IReference<T> / IReferenceArray<UInt8> with IPropertyValue: MF's own boxes
/// ("class Windows.Foundation.IReference`1<UInt32> iids 3 {4bd682dd-...}
/// {00000038-...} {513ef3af-...}", "type 5 numeric 0").
class MfWinrtValue final : public MfWinrtObject {
public:
    static constexpr MfKind kKind = MfKind::WinrtValue;
    MfWinrtValue(MfRuntime& rt, BoxValue v) : MfWinrtObject(rt, MfIface::PropertyValue), m_v(std::move(v)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }

protected:
    [[nodiscard]] std::optional<MfIface> query_own(const MfGuid& iid) const override {
        if (iid == MfObjectTable::iid(MfIface::PropertyValue)) return MfIface::PropertyValue;
        if (iid == ref_iid()) return m_v.type == BoxValue::T::Bytes ? MfIface::WinrtReferenceArray : MfIface::WinrtReference;
        return std::nullopt;
    }
    [[nodiscard]] std::u16string_view runtime_class() const override {
        switch (m_v.type) {
            case BoxValue::T::UInt32: return u"Windows.Foundation.IReference`1<UInt32>";
            case BoxValue::T::UInt64: return u"Windows.Foundation.IReference`1<UInt64>";
            case BoxValue::T::Double: return u"Windows.Foundation.IReference`1<Double>";
            case BoxValue::T::Guid: return u"Windows.Foundation.IReference`1<Guid>";
            case BoxValue::T::String: return u"Windows.Foundation.IReference`1<String>";
            default: return u"Windows.Foundation.IReferenceArray`1<UInt8>";
        }
    }
    [[nodiscard]] std::vector<MfGuid> iids() const override {
        return {MfObjectTable::iid(MfIface::PropertyValue), MfObjectTable::iid(MfIface::WeakReferenceSource), ref_iid()};
    }
    [[nodiscard]] u64 call_own(MfIface iface, u32 slot, Marshaler& m) override {
        if (iface == MfIface::WinrtReference || iface == MfIface::WinrtReferenceArray) {
            if (slot != 6) return E_NOTIMPL_;
            return reference_value(m);
        }
        return property_value(slot, m);
    }

private:
    [[nodiscard]] MfGuid ref_iid() const {
        switch (m_v.type) {
            case BoxValue::T::UInt32: return kIidRefUInt32;
            case BoxValue::T::UInt64: return kIidRefUInt64;
            case BoxValue::T::Double: return kIidRefDouble;
            case BoxValue::T::Guid: return kIidRefGuid;
            case BoxValue::T::String: return kIidRefString;
            default: return kIidRefArrayUInt8;
        }
    }
    [[nodiscard]] u32 property_type() const {
        switch (m_v.type) {
            case BoxValue::T::UInt32: return kPtUInt32;
            case BoxValue::T::UInt64: return kPtUInt64;
            case BoxValue::T::Double: return kPtDouble;
            case BoxValue::T::Guid: return kPtGuid;
            case BoxValue::T::String: return kPtString;
            default: return kPtUInt8Array;
        }
    }
    [[nodiscard]] bool numeric() const {
        return m_v.type == BoxValue::T::UInt32 || m_v.type == BoxValue::T::UInt64 || m_v.type == BoxValue::T::Double;
    }
    u32 reference_value(Marshaler& m) {
        const GuestAddr p = m.arg_ptr(1);
        if (p == 0) return E_POINTER_;
        switch (m_v.type) {
            case BoxValue::T::UInt32: return m.write_u32(p, static_cast<u32>(m_v.u)).is_ok() ? S_OK_ : E_POINTER_;
            case BoxValue::T::UInt64: return m.write_u64(p, m_v.u).is_ok() ? S_OK_ : E_POINTER_;
            case BoxValue::T::Double: return m.write_struct<double>(p, m_v.d).is_ok() ? S_OK_ : E_POINTER_;
            case BoxValue::T::Guid: return MfAttributeStore::write_guid(m, p, m_v.g) ? S_OK_ : E_POINTER_;
            case BoxValue::T::String: return out_hstring(m_rt, m, m_v.s, p);
            default: return bytes_out(m, p, m.arg_ptr(2));
        }
    }
    u32 bytes_out(Marshaler& m, GuestAddr len, GuestAddr data) {
        if (len == 0 || data == 0) return E_POINTER_;
        GuestAddr buf = 0;
        if (!m_v.bytes.empty()) {
            buf = m_rt.task_alloc(m_v.bytes.size());
            if (buf == 0) return E_OUTOFMEMORY_;
            (void)m.memory().write_bytes(buf, m_v.bytes.data(), m_v.bytes.size());
        }
        (void)m.write_u32(len, static_cast<u32>(m_v.bytes.size()));
        return m.write_ptr(data, buf).is_ok() ? S_OK_ : E_POINTER_;
    }
    /// Int16Array (27) .. DoubleArray (34) of the byte array: every byte fits.
    u32 numeric_array_out(Marshaler& m, u32 slot, GuestAddr len, GuestAddr data) {
        if (len == 0 || data == 0) return E_POINTER_;
        static constexpr usize kWidth[] = {2, 2, 4, 4, 8, 8, 4, 8};
        const usize w = kWidth[slot - 27];
        const usize n = m_v.bytes.size();
        GuestAddr buf = 0;
        if (n != 0) {
            buf = m_rt.task_alloc(n * w);
            if (buf == 0) return E_OUTOFMEMORY_;
            for (usize i = 0; i < n; ++i) {
                const u8 b = m_v.bytes[i];
                u8 cell[8] = {};
                if (slot == 33) {
                    const float f = b;
                    std::memcpy(cell, &f, 4);
                } else if (slot == 34) {
                    const double d = b;
                    std::memcpy(cell, &d, 8);
                } else {
                    const u64 v = b;
                    std::memcpy(cell, &v, w);
                }
                (void)m.memory().write_bytes(buf + i * w, cell, w);
            }
        }
        (void)m.write_u32(len, static_cast<u32>(n));
        return m.write_ptr(data, buf).is_ok() ? S_OK_ : E_POINTER_;
    }
    /// A numeric target of width @p bytes: lossless or DISP_E_OVERFLOW
    /// ("box u32 fffffff0 GetInt32 8002000a", "box double 3 GetUInt8 00000000 3",
    /// "box double -2.5 GetInt64 8002000a", "box u64 max GetDouble 8002000a").
    u32 integer_out(Marshaler& m, GuestAddr p, usize bytes, bool is_signed) {
        if (p == 0) return E_POINTER_;
        (void)m.memory().write_bytes(p, std::array<u8, 8>{}.data(), bytes);
        const double lo = is_signed ? -std::ldexp(1.0, static_cast<int>(bytes * 8 - 1)) : 0.0;
        const double hi_excl = is_signed ? std::ldexp(1.0, static_cast<int>(bytes * 8 - 1))
                                         : std::ldexp(1.0, static_cast<int>(bytes * 8));
        u64 bits = 0;
        if (m_v.type == BoxValue::T::Double) {
            const double d = m_v.d;
            if (!std::isfinite(d) || d != std::trunc(d) || d < lo || d >= hi_excl) return DISP_E_OVERFLOW_;
            bits = is_signed ? static_cast<u64>(static_cast<i64>(d)) : static_cast<u64>(d);
        } else {
            const u64 v = m_v.u;
            const u64 max = is_signed ? (u64{1} << (bytes * 8 - 1)) - 1 : (bytes == 8 ? ~u64{0} : (u64{1} << (bytes * 8)) - 1);
            if (v > max) return DISP_E_OVERFLOW_;
            bits = v;
        }
        (void)m.memory().write_bytes(p, reinterpret_cast<const u8*>(&bits), bytes);
        return S_OK_;
    }
    u32 float_out(Marshaler& m, GuestAddr p, bool single) {
        if (p == 0) return E_POINTER_;
        if (single) (void)m.write_u32(p, 0); else (void)m.write_u64(p, 0);
        const double d = m_v.type == BoxValue::T::Double ? m_v.d : static_cast<double>(m_v.u);
        if (m_v.type != BoxValue::T::Double) {
            // Lossless only: "box u32 fffffff0 GetSingle 8002000a", "box u64 max GetDouble 8002000a".
            if (d >= std::ldexp(1.0, 64)) return DISP_E_OVERFLOW_;
            if (single) {
                const float f = static_cast<float>(m_v.u);
                if (static_cast<double>(f) >= std::ldexp(1.0, 64) || static_cast<u64>(f) != m_v.u) return DISP_E_OVERFLOW_;
                return m.write_struct<float>(p, f).is_ok() ? S_OK_ : E_POINTER_;
            }
            if (static_cast<u64>(d) != m_v.u) return DISP_E_OVERFLOW_;
            return m.write_struct<double>(p, d).is_ok() ? S_OK_ : E_POINTER_;
        }
        if (single) {
            const float f = static_cast<float>(d);  // "box double 1e20 GetSingle 8002000a"
            if (!(static_cast<double>(f) == d)) return DISP_E_OVERFLOW_;
            return m.write_struct<float>(p, f).is_ok() ? S_OK_ : E_POINTER_;
        }
        return m.write_struct<double>(p, d).is_ok() ? S_OK_ : E_POINTER_;
    }
    /// A target the box's type does not convert to: the out zeroed,
    /// TYPE_E_TYPEMISMATCH ("GetChar16 80028ca0 0", "GetGuid 80028ca0 {0...}").
    u32 mismatch(Marshaler& m, GuestAddr p, usize bytes) {
        if (p == 0) return E_POINTER_;
        const std::array<u8, 16> z{};
        (void)m.memory().write_bytes(p, z.data(), bytes);
        return TYPE_E_TYPEMISMATCH_;
    }
    u32 property_value(u32 slot, Marshaler& m) {
        const GuestAddr p = m.arg_ptr(1);
        const usize ptr = m.cpu_is_64bit() ? 8 : 4;
        switch (slot) {
            case 6:  // get_Type
                if (p == 0) return E_POINTER_;
                return m.write_u32(p, property_type()).is_ok() ? S_OK_ : E_POINTER_;
            case 7:  // get_IsNumericScalar: "u64 IsNumericScalar 0"
                if (p == 0) return E_POINTER_;
                return m.write_u8(p, 0).is_ok() ? S_OK_ : E_POINTER_;
            case 8: return numeric() ? integer_out(m, p, 1, false) : mismatch(m, p, 1);   // GetUInt8
            case 9: return numeric() ? integer_out(m, p, 2, true) : mismatch(m, p, 2);    // GetInt16
            case 10: return numeric() ? integer_out(m, p, 2, false) : mismatch(m, p, 2);  // GetUInt16
            case 11: return numeric() ? integer_out(m, p, 4, true) : mismatch(m, p, 4);   // GetInt32
            case 12: return numeric() ? integer_out(m, p, 4, false) : mismatch(m, p, 4);  // GetUInt32
            case 13: return numeric() ? integer_out(m, p, 8, true) : mismatch(m, p, 8);   // GetInt64
            case 14: return numeric() ? integer_out(m, p, 8, false) : mismatch(m, p, 8);  // GetUInt64
            case 15: return numeric() ? float_out(m, p, true) : mismatch(m, p, 4);        // GetSingle
            case 16: return numeric() ? float_out(m, p, false) : mismatch(m, p, 8);       // GetDouble
            case 17: return mismatch(m, p, 2);                                            // GetChar16
            case 18: return mismatch(m, p, 1);                                            // GetBoolean
            case 19:  // GetString: a string, or a GUID as "3231564e-0000-..." (lower case, no braces)
                if (m_v.type == BoxValue::T::String) return out_hstring(m_rt, m, m_v.s, p);
                if (m_v.type == BoxValue::T::Guid) return out_hstring(m_rt, m, guid_text(m_v.g, false, false), p);
                return mismatch(m, p, ptr);
            case 20:  // GetGuid: a GUID, or a string in "{...}" form ("box string guid GetGuid 00000000")
                if (m_v.type == BoxValue::T::Guid) {
                    if (p == 0) return E_POINTER_;
                    return MfAttributeStore::write_guid(m, p, m_v.g) ? S_OK_ : E_POINTER_;
                }
                if (m_v.type == BoxValue::T::String && m_v.s.size() == 38 && m_v.s.front() == u'{') {
                    if (auto g = parse_guid(m_v.s)) {
                        if (p == 0) return E_POINTER_;
                        return MfAttributeStore::write_guid(m, p, *g) ? S_OK_ : E_POINTER_;
                    }
                }
                return mismatch(m, p, 16);
            case 21: case 22: return mismatch(m, p, 8);  // GetDateTime / GetTimeSpan
            case 23: case 24: return mismatch(m, p, 8);  // GetPoint / GetSize
            case 25: return mismatch(m, p, 16);          // GetRect
            case 26:  // GetUInt8Array
                if (m_v.type == BoxValue::T::Bytes) return bytes_out(m, p, m.arg_ptr(2));
                [[fallthrough]];
            case 27: case 28: case 29: case 30: case 31: case 32: case 33: case 34:
                // The numeric array getters convert a byte array element by
                // element ("box blob 2 GetInt32Array 00000000 2").
                if (slot != 26 && m_v.type == BoxValue::T::Bytes) return numeric_array_out(m, slot, p, m.arg_ptr(2));
                [[fallthrough]];
            default:
                if (slot >= 26 && slot <= 44) {  // the array getters: "GetInt32Array 80028ca0 0"
                    if (p == 0 || m.arg_ptr(2) == 0) return E_POINTER_;
                    (void)m.write_u32(p, 0);
                    (void)m.write_ptr(m.arg_ptr(2), 0);
                    return TYPE_E_TYPEMISMATCH_;
                }
                return E_NOTIMPL_;
        }
    }

    BoxValue m_v;
};

GuestAddr make_box(MfRuntime& rt, Marshaler& m, BoxValue v) {
    auto box = std::make_shared<MfWinrtValue>(rt, std::move(v));
    return rt.table.create(m, box, MfIface::PropertyValue);
}

// ---- the property set -----------------------------------------------------------

struct MapEntry {
    MfGuid key;
    GuestAddr value{0};  ///< one reference held (0: a null value)
};

class MfWinrtPropertySet final : public MfWinrtObject {
public:
    static constexpr MfKind kKind = MfKind::WinrtPropertySet;
    explicit MfWinrtPropertySet(MfRuntime& rt) : MfWinrtObject(rt, MfIface::WinrtMap) { reset_bins(17); }
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }

    // ---- host access ----
    [[nodiscard]] u64 version() const {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        return m_version;
    }
    [[nodiscard]] u32 size() const {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        return static_cast<u32>(m_count);
    }
    /// The value at @p key with a reference added (0 for a null value).
    [[nodiscard]] bool lookup(Marshaler& m, const MfGuid& key, GuestAddr& value) {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        const MapEntry* e = find_locked(key);
        if (!e) return false;
        value = e->value;
        if (value) m_rt.add_ref(m, value);
        return true;
    }
    /// Stores @p value (its reference passes to the set) at @p key.
    bool insert(Marshaler& m, const MfGuid& key, GuestAddr value) {
        GuestAddr old = 0;
        bool replaced = false;
        {
            std::lock_guard<std::recursive_mutex> lock(m_mutex);
            ++m_version;
            if (MapEntry* e = find_locked(key)) {
                old = e->value;
                e->value = value;
                replaced = true;
            } else {
                m_bins[fnv1a(key) % m_bins.size()].insert(m_bins[fnv1a(key) % m_bins.size()].begin(), MapEntry{key, value});
                ++m_count;
                if (m_count > m_hi) rehash_locked(pick_bins(m_count));
            }
        }
        if (old) (void)m_rt.release(m, old);
        return replaced;
    }
    bool remove(Marshaler& m, const MfGuid& key) {
        GuestAddr old = 0;
        {
            std::lock_guard<std::recursive_mutex> lock(m_mutex);
            auto& bin = m_bins[fnv1a(key) % m_bins.size()];
            auto it = std::find_if(bin.begin(), bin.end(), [&](const MapEntry& e) { return e.key == key; });
            if (it == bin.end()) return false;
            ++m_version;
            old = it->value;
            bin.erase(it);
            --m_count;
            if (m_count < m_lo) rehash_locked(pick_bins(m_count));
        }
        if (old) (void)m_rt.release(m, old);
        return true;
    }
    void clear(Marshaler& m) {
        std::vector<GuestAddr> old;
        {
            std::lock_guard<std::recursive_mutex> lock(m_mutex);
            ++m_version;
            for (auto& b : m_bins)
                for (auto& e : b)
                    if (e.value) old.push_back(e.value);
            reset_bins(17);
        }
        for (GuestAddr v : old) (void)m_rt.release(m, v);
    }
    /// Every entry in iteration order, each value with a reference added.
    [[nodiscard]] std::vector<MapEntry> snapshot(Marshaler& m, u64* version_out = nullptr) {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        std::vector<MapEntry> out;
        out.reserve(m_count);
        for (auto& b : m_bins)
            for (auto& e : b) {
                if (e.value) m_rt.add_ref(m, e.value);
                out.push_back(e);
            }
        if (version_out) *version_out = m_version;
        return out;
    }
    void on_final_release(Marshaler& m) override { clear(m); }

    /// The set's lock, for a read-modify-write over several calls
    /// (MediaRatio's put_Numerator / put_Denominator).
    [[nodiscard]] std::recursive_mutex& mutex() const { return m_mutex; }

    /// The guest IMap cell (the set's primary cell).
    [[nodiscard]] GuestAddr cell() const { return m_rt.table.primary_cell(*this); }

protected:
    [[nodiscard]] std::optional<MfIface> query_own(const MfGuid& iid) const override {
        if (iid == MfObjectTable::iid(MfIface::WinrtMap)) return MfIface::WinrtMap;
        if (iid == MfObjectTable::iid(MfIface::WinrtIterable)) return MfIface::WinrtIterable;
        return std::nullopt;
    }
    [[nodiscard]] std::u16string_view runtime_class() const override {
        return u"Windows.Media.MediaProperties.MediaPropertySet";
    }
    [[nodiscard]] std::vector<MfGuid> iids() const override {
        // "[map] class Windows.Media.MediaProperties.MediaPropertySet iids 3 {5ee3189c-...} {00000038-...} {f3b20528-...}"
        return {MfObjectTable::iid(MfIface::WinrtMap), MfObjectTable::iid(MfIface::WeakReferenceSource),
                MfObjectTable::iid(MfIface::WinrtIterable)};
    }
    [[nodiscard]] u64 call_own(MfIface iface, u32 slot, Marshaler& m) override;

private:
    void reset_bins(u32 n) {
        m_bins.assign(n, {});
        m_count = 0;
        update_thresholds();
    }
    void update_thresholds() {
        m_hi = static_cast<usize>(2.25 * static_cast<double>(m_bins.size()));
        m_lo = static_cast<usize>(0.25 * static_cast<double>(m_bins.size()));
        if (m_lo < 17) m_lo = 0;  // "left 4 keys" still in 53 bins
    }
    void rehash_locked(u32 n) {
        if (n == m_bins.size()) return;
        std::vector<std::vector<MapEntry>> next(n);
        for (auto& b : m_bins)
            for (auto& e : b) {
                auto& d = next[fnv1a(e.key) % n];
                d.insert(d.begin(), e);
            }
        m_bins = std::move(next);
        update_thresholds();
    }
    [[nodiscard]] MapEntry* find_locked(const MfGuid& key) {
        auto& bin = m_bins[fnv1a(key) % m_bins.size()];
        for (auto& e : bin)
            if (e.key == key) return &e;
        return nullptr;
    }

    /// Recursive, as MfAttributeStore's: a value's AddRef / Release is a
    /// guest call that may re-enter this map (HasKey, Lookup, Insert) on the
    /// same thread.
    mutable std::recursive_mutex m_mutex;
    std::vector<std::vector<MapEntry>> m_bins;
    usize m_count{0}, m_hi{0}, m_lo{0};
    u64 m_version{0};
};

/// IKeyValuePair<Guid, Object>: "[pair] class ...IKeyValuePair`2<Guid, Object> iids 2".
class MfWinrtPair final : public MfWinrtObject {
public:
    static constexpr MfKind kKind = MfKind::WinrtKeyValuePair;
    MfWinrtPair(MfRuntime& rt, MapEntry e) : MfWinrtObject(rt, MfIface::WinrtKeyValuePair), m_e(e) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    void on_final_release(Marshaler& m) override {
        if (m_e.value) (void)m_rt.release(m, m_e.value);
        m_e.value = 0;
    }

protected:
    [[nodiscard]] std::optional<MfIface> query_own(const MfGuid& iid) const override {
        if (iid == MfObjectTable::iid(MfIface::WinrtKeyValuePair)) return MfIface::WinrtKeyValuePair;
        return std::nullopt;
    }
    [[nodiscard]] std::u16string_view runtime_class() const override {
        return u"Windows.Foundation.Collections.IKeyValuePair`2<Guid, Object>";
    }
    [[nodiscard]] std::vector<MfGuid> iids() const override {
        return {MfObjectTable::iid(MfIface::WinrtKeyValuePair), MfObjectTable::iid(MfIface::WeakReferenceSource)};
    }
    [[nodiscard]] u64 call_own(MfIface, u32 slot, Marshaler& m) override {
        const GuestAddr p = m.arg_ptr(1);
        if (p == 0) return E_POINTER_;
        if (slot == 6) return MfAttributeStore::write_guid(m, p, m_e.key) ? S_OK_ : E_POINTER_;  // get_Key
        if (slot == 7) {  // get_Value: "pair value is the map's same"
            if (m_e.value) m_rt.add_ref(m, m_e.value);
            return m.write_ptr(p, m_e.value).is_ok() ? S_OK_ : E_POINTER_;
        }
        return E_NOTIMPL_;
    }

private:
    MapEntry m_e;
};

GuestAddr make_pair(MfRuntime& rt, Marshaler& m, const MapEntry& e) {
    if (e.value) rt.add_ref(m, e.value);
    auto p = std::make_shared<MfWinrtPair>(rt, e);
    const GuestAddr cell = rt.table.create(m, p, MfIface::WinrtKeyValuePair);
    if (cell == 0 && e.value) (void)rt.release(m, e.value);
    return cell;
}

/// IIterator<IKeyValuePair<Guid, Object>>: a snapshot of the set at First,
/// valid while the set's version is unchanged ("after insert Current 8000000c",
/// "MoveNext at end 8000000b 0", "GetMany at end 00000000 0").
class MfWinrtIterator final : public MfWinrtObject {
public:
    static constexpr MfKind kKind = MfKind::WinrtIterator;
    MfWinrtIterator(MfRuntime& rt, std::shared_ptr<MfWinrtPropertySet> set, GuestAddr set_cell,
                    std::vector<MapEntry> items, u64 version)
        : MfWinrtObject(rt, MfIface::WinrtIterator), m_set(std::move(set)), m_set_cell(set_cell),
          m_items(std::move(items)), m_version(version) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    void on_final_release(Marshaler& m) override {
        for (auto& e : m_items)
            if (e.value) (void)m_rt.release(m, e.value);
        m_items.clear();
        if (m_set_cell) (void)m_rt.release(m, m_set_cell);
        m_set_cell = 0;
    }

protected:
    [[nodiscard]] std::optional<MfIface> query_own(const MfGuid& iid) const override {
        if (iid == MfObjectTable::iid(MfIface::WinrtIterator)) return MfIface::WinrtIterator;
        return std::nullopt;
    }
    [[nodiscard]] std::u16string_view runtime_class() const override {
        return u"Windows.Foundation.Collections.IIterator`1<Windows.Foundation.Collections.IKeyValuePair`2<Guid, Object>>";
    }
    [[nodiscard]] std::vector<MfGuid> iids() const override {
        return {MfObjectTable::iid(MfIface::WinrtIterator), MfObjectTable::iid(MfIface::WeakReferenceSource)};
    }
    [[nodiscard]] u64 call_own(MfIface, u32 slot, Marshaler& m) override {
        const GuestAddr p = m.arg_ptr(1);
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        const bool changed = m_set->version() != m_version;
        switch (slot) {
            case 6: {  // get_Current
                if (p == 0) return E_POINTER_;
                (void)m.write_ptr(p, 0);
                if (changed) return E_CHANGED_STATE_;
                if (m_index >= m_items.size()) return E_BOUNDS_;
                const GuestAddr pair = make_pair(m_rt, m, m_items[m_index]);  // "Current twice different"
                if (pair == 0) return E_OUTOFMEMORY_;
                return m.write_ptr(p, pair).is_ok() ? S_OK_ : E_POINTER_;
            }
            case 7:  // get_HasCurrent ("after insert HasCurrent 00000000 1")
                if (p == 0) return E_POINTER_;
                return m.write_u8(p, m_index < m_items.size() ? 1 : 0).is_ok() ? S_OK_ : E_POINTER_;
            case 8:  // MoveNext
                if (p == 0) return E_POINTER_;
                (void)m.write_u8(p, 0);
                if (changed) return E_CHANGED_STATE_;
                if (m_index >= m_items.size()) return E_BOUNDS_;
                ++m_index;
                return m.write_u8(p, m_index < m_items.size() ? 1 : 0).is_ok() ? S_OK_ : E_POINTER_;
            case 9: {  // GetMany(capacity, items, actual)
                const u32 capacity = m.arg32(1);
                const GuestAddr items = m.arg_ptr(2), actual = m.arg_ptr(3);
                if (actual == 0 || (capacity != 0 && items == 0)) return E_POINTER_;
                (void)m.write_u32(actual, 0);
                if (changed) return E_CHANGED_STATE_;
                const usize ptr = m.cpu_is_64bit() ? 8 : 4;
                u32 n = 0;
                while (n < capacity && m_index < m_items.size()) {
                    const GuestAddr pair = make_pair(m_rt, m, m_items[m_index]);
                    if (pair == 0) break;
                    (void)m.write_ptr(items + ptr * n, pair);
                    ++n;
                    ++m_index;
                }
                return m.write_u32(actual, n).is_ok() ? S_OK_ : E_POINTER_;
            }
            default: return E_NOTIMPL_;
        }
    }

private:
    std::recursive_mutex m_mutex;  // make_pair adds references through guest calls
    std::shared_ptr<MfWinrtPropertySet> m_set;
    GuestAddr m_set_cell;
    std::vector<MapEntry> m_items;
    u64 m_version;
    usize m_index{0};
};

/// First on the set (or a view of it): an iterator over a snapshot.
u32 make_iterator(MfRuntime& rt, Marshaler& m, const std::shared_ptr<MfWinrtPropertySet>& set, GuestAddr out) {
    if (out == 0) return E_POINTER_;
    u64 version = 0;
    auto items = set->snapshot(m, &version);
    const GuestAddr set_cell = set->cell();
    rt.add_ref(m, set_cell);
    auto it = std::make_shared<MfWinrtIterator>(rt, set, set_cell, std::move(items), version);
    const GuestAddr cell = rt.table.create(m, it, MfIface::WinrtIterator);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_;
    }
    return m.write_ptr(out, cell).is_ok() ? S_OK_ : E_POINTER_;
}

/// IMapView<Guid, Object> over the set, valid while its version is unchanged
/// ("view size after replace 8000000c", "view Split 00000000 null null").
class MfWinrtMapView final : public MfWinrtObject {
public:
    static constexpr MfKind kKind = MfKind::WinrtMapView;
    MfWinrtMapView(MfRuntime& rt, std::shared_ptr<MfWinrtPropertySet> set, GuestAddr set_cell)
        : MfWinrtObject(rt, MfIface::WinrtMapView), m_set(std::move(set)), m_set_cell(set_cell),
          m_version(m_set->version()) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    void on_final_release(Marshaler& m) override {
        if (m_set_cell) (void)m_rt.release(m, m_set_cell);
        m_set_cell = 0;
    }

protected:
    [[nodiscard]] std::optional<MfIface> query_own(const MfGuid& iid) const override {
        if (iid == MfObjectTable::iid(MfIface::WinrtMapView)) return MfIface::WinrtMapView;
        if (iid == MfObjectTable::iid(MfIface::WinrtIterable)) return MfIface::WinrtIterable;
        return std::nullopt;
    }
    [[nodiscard]] std::u16string_view runtime_class() const override {
        return u"Windows.Foundation.Collections.IMapView`2<Guid, Object>";
    }
    [[nodiscard]] std::vector<MfGuid> iids() const override {
        return {MfObjectTable::iid(MfIface::WinrtMapView), MfObjectTable::iid(MfIface::WeakReferenceSource),
                MfObjectTable::iid(MfIface::WinrtIterable)};
    }
    [[nodiscard]] u64 call_own(MfIface iface, u32 slot, Marshaler& m) override {
        const bool changed = m_set->version() != m_version;
        if (iface == MfIface::WinrtIterable) {
            if (slot != 6) return E_NOTIMPL_;
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_;
            if (changed) {
                (void)m.write_ptr(out, 0);
                return E_CHANGED_STATE_;  // "view First after insert 8000000c null"
            }
            return make_iterator(m_rt, m, m_set, out);
        }
        switch (slot) {
            case 6: {  // Lookup(GUID, IInspectable**)
                usize i = 1;
                const MfGuid key = mf_read_guid_arg(m, i);
                const GuestAddr out = m.arg_ptr(i);
                if (out == 0) return E_POINTER_;
                (void)m.write_ptr(out, 0);
                if (changed) return E_CHANGED_STATE_;
                GuestAddr v = 0;
                if (!m_set->lookup(m, key, v)) return E_BOUNDS_;
                return m.write_ptr(out, v).is_ok() ? S_OK_ : E_POINTER_;
            }
            case 7: {  // get_Size
                const GuestAddr out = m.arg_ptr(1);
                if (out == 0) return E_POINTER_;
                if (changed) return E_CHANGED_STATE_;  // "view size after insert 8000000c 9" (untouched)
                return m.write_u32(out, m_set->size()).is_ok() ? S_OK_ : E_POINTER_;
            }
            case 8: {  // HasKey(GUID, boolean*)
                usize i = 1;
                const MfGuid key = mf_read_guid_arg(m, i);
                const GuestAddr out = m.arg_ptr(i);
                if (out == 0) return E_POINTER_;
                if (changed) return E_CHANGED_STATE_;  // "view HasKey -> 8000000c 9"
                GuestAddr v = 0;
                const bool has = m_set->lookup(m, key, v);
                if (v) (void)m_rt.release(m, v);
                return m.write_u8(out, has ? 1 : 0).is_ok() ? S_OK_ : E_POINTER_;
            }
            case 9: {  // Split(first, second): no halves for a hash map's view
                const GuestAddr a = m.arg_ptr(1), b = m.arg_ptr(2);
                if (a == 0 || b == 0) return E_POINTER_;
                (void)m.write_ptr(a, 0);
                (void)m.write_ptr(b, 0);
                return changed ? E_CHANGED_STATE_ : S_OK_;
            }
            default: return E_NOTIMPL_;
        }
    }

private:
    std::shared_ptr<MfWinrtPropertySet> m_set;
    GuestAddr m_set_cell;
    u64 m_version;
};

u64 MfWinrtPropertySet::call_own(MfIface iface, u32 slot, Marshaler& m) {
    auto self = std::static_pointer_cast<MfWinrtPropertySet>(shared_from_this());
    if (iface == MfIface::WinrtIterable) {
        if (slot != 6) return E_NOTIMPL_;
        return make_iterator(m_rt, m, self, m.arg_ptr(1));
    }
    switch (slot) {
        case 6: {  // Lookup(GUID, IInspectable**): "Lookup absent -> 8000000b null"
            usize i = 1;
            const MfGuid key = mf_read_guid_arg(m, i);
            const GuestAddr out = m.arg_ptr(i);
            if (out == 0) return E_POINTER_;
            (void)m.write_ptr(out, 0);
            GuestAddr v = 0;
            if (!lookup(m, key, v)) return E_BOUNDS_;
            return m.write_ptr(out, v).is_ok() ? S_OK_ : E_POINTER_;
        }
        case 7: {  // get_Size
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_;
            return m.write_u32(out, size()).is_ok() ? S_OK_ : E_POINTER_;
        }
        case 8: {  // HasKey: "HasKey absent -> 00000000 0"
            usize i = 1;
            const MfGuid key = mf_read_guid_arg(m, i);
            const GuestAddr out = m.arg_ptr(i);
            if (out == 0) return E_POINTER_;
            GuestAddr v = 0;
            const bool has = lookup(m, key, v);
            if (v) (void)m_rt.release(m, v);
            return m.write_u8(out, has ? 1 : 0).is_ok() ? S_OK_ : E_POINTER_;
        }
        case 9: {  // GetView: "GetView twice different"
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_;
            const GuestAddr set_cell = cell();
            m_rt.add_ref(m, set_cell);
            auto view = std::make_shared<MfWinrtMapView>(m_rt, self, set_cell);
            const GuestAddr c = m_rt.table.create(m, view, MfIface::WinrtMapView);
            if (c == 0) {
                (void)m.write_ptr(out, 0);
                return E_OUTOFMEMORY_;
            }
            return m.write_ptr(out, c).is_ok() ? S_OK_ : E_POINTER_;
        }
        case 10: {  // Insert(GUID, IInspectable*, boolean* replaced): "Insert existing -> 00000000 rep 1"
            usize i = 1;
            const MfGuid key = mf_read_guid_arg(m, i);
            const GuestAddr value = m.arg_ptr(i), replaced = m.arg_ptr(i + 1);
            if (replaced == 0) return E_POINTER_;
            if (value) m_rt.add_ref(m, value);
            const bool rep = insert(m, key, value);
            return m.write_u8(replaced, rep ? 1 : 0).is_ok() ? S_OK_ : E_POINTER_;
        }
        case 11: {  // Remove(GUID): "Remove absent -> 8000000b"
            usize i = 1;
            const MfGuid key = mf_read_guid_arg(m, i);
            return remove(m, key) ? S_OK_ : E_BOUNDS_;
        }
        case 12: clear(m); return S_OK_;  // Clear
        default: return E_NOTIMPL_;
    }
}

/// The value at @p key of @p set as a UINT64 / UINT32 / GUID through the
/// value's IPropertyValue; false when absent, null or not convertible.
bool set_u64(MfRuntime& rt, Marshaler& m, MfWinrtPropertySet& set, const MfGuid& key, u64& out) {
    GuestAddr v = 0;
    if (!set.lookup(m, key, v) || v == 0) return false;
    const u32 hr = pv_scalar(rt, m, v, kPvGetUInt64, out);
    (void)rt.release(m, v);
    return !failed(hr);
}

/// MediaRatio over (set, key): reads and writes the UINT64 at the key on each
/// call ("other ratio reads 24/0", "FrameRate twice different").
class MfWinrtRatio final : public MfWinrtObject {
public:
    static constexpr MfKind kKind = MfKind::MediaRatio;
    MfWinrtRatio(MfRuntime& rt, std::shared_ptr<MfWinrtPropertySet> set, GuestAddr set_cell, MfGuid key)
        : MfWinrtObject(rt, MfIface::MediaRatio), m_set(std::move(set)), m_set_cell(set_cell), m_key(key) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    void on_final_release(Marshaler& m) override {
        if (m_set_cell) (void)m_rt.release(m, m_set_cell);
        m_set_cell = 0;
    }

protected:
    [[nodiscard]] std::optional<MfIface> query_own(const MfGuid& iid) const override {
        if (iid == MfObjectTable::iid(MfIface::MediaRatio)) return MfIface::MediaRatio;
        return std::nullopt;
    }
    [[nodiscard]] std::u16string_view runtime_class() const override { return u"Windows.Media.MediaProperties.MediaRatio"; }
    [[nodiscard]] std::vector<MfGuid> iids() const override {
        return {MfObjectTable::iid(MfIface::MediaRatio), MfObjectTable::iid(MfIface::WeakReferenceSource)};
    }
    [[nodiscard]] u64 call_own(MfIface, u32 slot, Marshaler& m) override {
        // One set-locked read-modify-write: the object is agile, and two
        // threads' puts must not lose one another's half.
        std::lock_guard<std::recursive_mutex> lock(m_set->mutex());
        u64 cur = 0;
        if (!set_u64(m_rt, m, *m_set, m_key, cur)) cur = 0;  // "FrameRate 00000000 00000000 0 00000000 0" over a Double
        switch (slot) {
            case 6:  // put_Numerator
                cur = (u64{m.arg32(1)} << 32) | (cur & 0xFFFFFFFFull);
                break;
            case 8:  // put_Denominator
                cur = (cur & ~0xFFFFFFFFull) | m.arg32(1);
                break;
            case 7: case 9: {
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_;  // "ratio get_Numerator(NULL) -> 80004003"
                const u32 v = slot == 7 ? static_cast<u32>(cur >> 32) : static_cast<u32>(cur);
                return m.write_u32(p, v).is_ok() ? S_OK_ : E_POINTER_;
            }
            default: return E_NOTIMPL_;
        }
        BoxValue b;
        b.type = BoxValue::T::UInt64;
        b.u = cur;
        const GuestAddr box = make_box(m_rt, m, std::move(b));
        if (box == 0) return E_OUTOFMEMORY_;
        (void)m_set->insert(m, m_key, box);
        return S_OK_;
    }

private:
    std::shared_ptr<MfWinrtPropertySet> m_set;
    GuestAddr m_set_cell;
    MfGuid m_key;
};

// ---- the encoding properties ------------------------------------------------------

class MfWinrtEncodingProperties final : public MfWinrtObject {
public:
    static constexpr MfKind kKind = MfKind::EncodingProperties;
    MfWinrtEncodingProperties(MfRuntime& rt, Kind kind, std::shared_ptr<MfWinrtPropertySet> set, GuestAddr set_cell)
        : MfWinrtObject(rt, MfIface::MediaEncodingProperties), m_kind(kind), m_set(std::move(set)), m_set_cell(set_cell) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    void on_final_release(Marshaler& m) override {
        if (m_set_cell) (void)m_rt.release(m, m_set_cell);
        m_set_cell = 0;
    }
    [[nodiscard]] MfWinrtPropertySet& set() { return *m_set; }
    [[nodiscard]] Kind kind() const { return m_kind; }
    bool guid_mode{false};  ///< put_Subtype took a GUID string ("[flag] after guid string")

    /// The interface @p iface of a new object made like this one (Copy).
    u32 copy(Marshaler& m, MfIface iface, GuestAddr out);

protected:
    [[nodiscard]] std::optional<MfIface> query_own(const MfGuid& iid) const override;
    [[nodiscard]] std::u16string_view runtime_class() const override {
        switch (m_kind) {
            case Kind::Video: return u"Windows.Media.MediaProperties.VideoEncodingProperties";
            case Kind::Audio: return u"Windows.Media.MediaProperties.AudioEncodingProperties";
            case Kind::Image: return u"Windows.Media.MediaProperties.ImageEncodingProperties";
            case Kind::Container: return u"Windows.Media.MediaProperties.ContainerEncodingProperties";
            default: return u"Windows.Media.MediaProperties.TimedMetadataEncodingProperties";
        }
    }
    [[nodiscard]] std::vector<MfGuid> iids() const override;
    [[nodiscard]] u64 call_own(MfIface iface, u32 slot, Marshaler& m) override;

private:
    [[nodiscard]] MfGuid subtype_key() const { return m_kind == Kind::Container ? kTranscodeContainerType : kSubtype; }
    u32 put_box(Marshaler& m, const MfGuid& key, BoxValue b) {
        const GuestAddr box = make_box(m_rt, m, std::move(b));
        if (box == 0) return E_OUTOFMEMORY_;
        (void)m_set->insert(m, key, box);
        return S_OK_;
    }
    u32 put_u32(Marshaler& m, const MfGuid& key, u32 v) {
        BoxValue b;
        b.type = BoxValue::T::UInt32;
        b.u = v;
        return put_box(m, key, std::move(b));
    }
    u32 put_u64(Marshaler& m, const MfGuid& key, u64 v) {
        BoxValue b;
        b.type = BoxValue::T::UInt64;
        b.u = v;
        return put_box(m, key, std::move(b));
    }
    /// A facet read straight into the caller's out through the value's
    /// IPropertyValue getter (its HRESULT and zeroing: "Bitrate 8002000a 0");
    /// an absent key reads 0.
    u32 direct(Marshaler& m, const MfGuid& key, u32 slot, GuestAddr out, usize bytes) {
        if (out == 0) return E_POINTER_;
        GuestAddr v = 0;
        if (!m_set->lookup(m, key, v) || v == 0) {
            const std::array<u8, 8> z{};
            (void)m.memory().write_bytes(out, z.data(), bytes);
            return S_OK_;
        }
        const u32 hr = pv_call(m_rt, m, v, slot, {out});
        (void)m_rt.release(m, v);
        return hr;
    }
    /// A UINT32 facet read into task memory: absent reads 0, a failure is
    /// returned with the out untouched ("Stereo 8002000a 77").
    u32 local_u32(Marshaler& m, const MfGuid& key, u32& out) {
        out = 0;
        GuestAddr v = 0;
        if (!m_set->lookup(m, key, v) || v == 0) return S_OK_;
        const u32 hr = pv_scalar(m_rt, m, v, kPvGetUInt32, out);
        (void)m_rt.release(m, v);
        return hr;
    }
    u32 size_part(Marshaler& m, GuestAddr out, bool width) {
        if (out == 0) return E_POINTER_;  // "video get_Width(NULL) -> 80004003"
        u64 cur = 0;
        if (!set_u64(m_rt, m, *m_set, kFrameSize, cur)) cur = 0;  // "video double 5.5 ... Width 00000000 0"
        return m.write_u32(out, width ? static_cast<u32>(cur >> 32) : static_cast<u32>(cur)).is_ok() ? S_OK_ : E_POINTER_;
    }
    u32 put_size_part(Marshaler& m, u32 v, bool width) {
        u64 cur = 0;
        if (!set_u64(m_rt, m, *m_set, kFrameSize, cur)) cur = 0;
        cur = width ? (u64{v} << 32) | (cur & 0xFFFFFFFFull) : (cur & ~0xFFFFFFFFull) | v;
        return put_u64(m, kFrameSize, cur);  // "[image put_Height] ... u64 480 (0x1e0)"
    }
    u32 ratio(Marshaler& m, const MfGuid& key, GuestAddr out) {
        if (out == 0) return E_POINTER_;
        const GuestAddr set_cell = m_set->cell();
        m_rt.add_ref(m, set_cell);
        auto r = std::make_shared<MfWinrtRatio>(m_rt, m_set, set_cell, key);
        const GuestAddr cell = m_rt.table.create(m, r, MfIface::MediaRatio);
        if (cell == 0) {
            (void)m.write_ptr(out, 0);
            return E_OUTOFMEMORY_;
        }
        return m.write_ptr(out, cell).is_ok() ? S_OK_ : E_POINTER_;
    }
    u32 get_user_data(Marshaler& m, GuestAddr len, GuestAddr data) {
        if (len == 0 || data == 0) return E_POINTER_;  // "GetFormatUserData(NULL, NULL) -> 80004003"
        GuestAddr v = 0;
        if (!m_set->lookup(m, kUserData, v) || v == 0) {  // "GetFormatUserData 00000000 0 null"
            (void)m.write_u32(len, 0);
            (void)m.write_ptr(data, 0);
            return S_OK_;
        }
        const u32 hr = pv_call(m_rt, m, v, kPvGetUInt8Array, {len, data});
        (void)m_rt.release(m, v);
        return hr;
    }
    u32 set_user_data(Marshaler& m, u32 len, GuestAddr data) {
        if (len == 0 || data == 0) {  // "[video user data 0]": the key removed
            (void)m_set->remove(m, kUserData);
            return S_OK_;
        }
        BoxValue b;
        b.type = BoxValue::T::Bytes;
        b.bytes.resize(len);
        if (m.memory().read_bytes(data, b.bytes.data(), len).is_err()) return E_POINTER_;
        return put_box(m, kUserData, std::move(b));
    }
    /// An uncompressed (PCM / Float) audio object with both a channel count
    /// and a sample size also gets MF_MT_AUDIO_BLOCK_ALIGNMENT = channels x
    /// bits / 8 in 32-bit arithmetic ("[PCM ChannelCount 2 BitsPerSample 7]
    /// ... u32 1", "[PCM ChannelCount 4294967295 BitsPerSample 16] ... u32
    /// 536870910"; AAC and the subtype-less object get none).
    u32 update_block_alignment(Marshaler& m) {
        GuestAddr v = 0;
        if (!m_set->lookup(m, kSubtype, v) || v == 0) return S_OK_;
        MfGuid sub{};
        const u32 sh = pv_scalar(m_rt, m, v, kPvGetGuid, sub);
        (void)m_rt.release(m, v);
        if (failed(sh) || (sub != kAudioPcm && sub != kAudioFloat)) return S_OK_;
        GuestAddr cv = 0, bv = 0;
        u32 c = 0, b = 0;
        const bool have_c = m_set->lookup(m, kNumChannels, cv) && cv != 0;
        const bool have_b = m_set->lookup(m, kBitsPerSample, bv) && bv != 0;
        const bool ok = have_c && have_b && !failed(pv_scalar(m_rt, m, cv, kPvGetUInt32, c)) &&
                        !failed(pv_scalar(m_rt, m, bv, kPvGetUInt32, b));
        if (cv) (void)m_rt.release(m, cv);
        if (bv) (void)m_rt.release(m, bv);
        if (!ok) return S_OK_;
        return put_u32(m, kBlockAlignment, (c * b) / 8u);
    }
    u32 get_subtype(Marshaler& m, GuestAddr out);
    u32 put_subtype(Marshaler& m, GuestAddr hs);
    u32 media_encoding(u32 slot, Marshaler& m);
    u32 video(MfIface iface, u32 slot, Marshaler& m);
    u32 audio(MfIface iface, u32 slot, Marshaler& m);

    Kind m_kind;
    std::shared_ptr<MfWinrtPropertySet> m_set;
    GuestAddr m_set_cell;
};

std::optional<MfIface> MfWinrtEncodingProperties::query_own(const MfGuid& iid) const {
    static constexpr MfIface kVideo[] = {MfIface::VideoEncodingProperties, MfIface::VideoEncodingProperties2,
                                         MfIface::VideoEncodingProperties3, MfIface::VideoEncodingProperties4,
                                         MfIface::VideoEncodingProperties5};
    static constexpr MfIface kAudio[] = {MfIface::AudioEncodingProperties, MfIface::AudioEncodingProperties2,
                                         MfIface::AudioEncodingProperties3,
                                         MfIface::AudioEncodingPropertiesWithFormatUserData};
    static constexpr MfIface kImage[] = {MfIface::ImageEncodingProperties, MfIface::ImageEncodingProperties2};
    static constexpr MfIface kContainer[] = {MfIface::ContainerEncodingProperties, MfIface::ContainerEncodingProperties2};
    static constexpr MfIface kTimed[] = {MfIface::TimedMetadataEncodingProperties};
    if (iid == MfObjectTable::iid(MfIface::MediaEncodingProperties)) return MfIface::MediaEncodingProperties;
    auto pick = [&](const auto& list) -> std::optional<MfIface> {
        for (MfIface f : list)
            if (iid == MfObjectTable::iid(f)) return f;
        return std::nullopt;
    };
    switch (m_kind) {
        case Kind::Video:
            if (iid == kIidVideoInternal) {
                unimplemented_once("VideoEncodingProperties: QueryInterface for {d3fe4147-978a-4943-a6c0-80021842eacd}");
                return std::nullopt;
            }
            return pick(kVideo);
        case Kind::Audio: return pick(kAudio);
        case Kind::Image: return pick(kImage);
        case Kind::Container: return pick(kContainer);
        default: return pick(kTimed);
    }
}

std::vector<MfGuid> MfWinrtEncodingProperties::iids() const {
    std::vector<MfGuid> v = {MfObjectTable::iid(MfIface::MediaEncodingProperties),
                             MfObjectTable::iid(MfIface::WeakReferenceSource)};
    auto add = [&](std::initializer_list<MfIface> l) {
        for (MfIface f : l) v.push_back(MfObjectTable::iid(f));
    };
    switch (m_kind) {
        case Kind::Video:  // "[NV12] iids 00000000 8 ..."
            add({MfIface::VideoEncodingProperties, MfIface::VideoEncodingProperties2, MfIface::VideoEncodingProperties3,
                 MfIface::VideoEncodingProperties4, MfIface::VideoEncodingProperties5});
            // Windows lists an eighth, undocumented {d3fe4147-...}; Vitreo refuses its QI
            // (documentation gap), so it is not listed either: a caller that QIs every
            // listed IID must get every one.
            break;
        case Kind::Audio:  // "[PCM] iids 00000000 6 ... {62bc7a16} {c45d54da} {98f10d79} {87600341}"
            add({MfIface::AudioEncodingProperties, MfIface::AudioEncodingProperties2,
                 MfIface::AudioEncodingPropertiesWithFormatUserData, MfIface::AudioEncodingProperties3});
            break;
        case Kind::Image: add({MfIface::ImageEncodingProperties, MfIface::ImageEncodingProperties2}); break;
        case Kind::Container: add({MfIface::ContainerEncodingProperties, MfIface::ContainerEncodingProperties2}); break;
        default: add({MfIface::TimedMetadataEncodingProperties}); break;
    }
    return v;
}

/// get_Subtype (mf_m7_winrt_fourth_probe "video fresh 00000000 \"\"", "u32 value
/// \"Unknown\"", "unknown guid \"{7A1C0760-...}\"", "image unknown guid
/// \"Unknown\"", "video flag then PCM guid \"{00000001-...}\"").
u32 MfWinrtEncodingProperties::get_subtype(Marshaler& m, GuestAddr out) {
    if (out == 0) return E_POINTER_;
    GuestAddr v = 0;
    if (!m_set->lookup(m, subtype_key(), v) || v == 0) return out_hstring(m_rt, m, u"", out);
    MfGuid g{};
    const u32 hr = pv_scalar(m_rt, m, v, kPvGetGuid, g);
    (void)m_rt.release(m, v);
    if (failed(hr)) return out_hstring(m_rt, m, u"Unknown", out);
    const bool braces_kind = m_kind == Kind::Video || m_kind == Kind::Audio || m_kind == Kind::Timed;
    if (guid_mode && braces_kind) return out_hstring(m_rt, m, guid_text(g, true, true), out);
    if (const char* name = guid_to_name(m_kind, g)) {
        std::u16string s;
        for (const char* p = name; *p; ++p) s += static_cast<char16_t>(*p);
        return out_hstring(m_rt, m, s, out);
    }
    return out_hstring(m_rt, m, braces_kind ? guid_text(g, true, true) : std::u16string(u"Unknown"), out);
}

/// put_Subtype: "" removes the key, a name of this kind's table sets its GUID,
/// a GUID string sets that GUID (the "GUID string" mode); else E_INVALIDARG.
u32 MfWinrtEncodingProperties::put_subtype(Marshaler& m, GuestAddr hs) {
    auto text = read_hstring(m_rt, m, hs);
    if (!text) return E_INVALIDARG_;
    if (text->empty()) {  // "spelling \"\" -> 00000000 get \"\" map - size 2", "[flag] then empty"
        (void)m_set->remove(m, subtype_key());
        return S_OK_;
    }
    BoxValue b;
    b.type = BoxValue::T::Guid;
    if (auto g = name_to_guid(m_kind, *text)) {
        b.g = *g;
        guid_mode = false;  // "[flag] after name \"NV12\""
    } else if (auto pg = parse_guid(*text)) {
        b.g = *pg;
        guid_mode = true;
    } else {
        return E_INVALIDARG_;  // "spelling \" NV12\" -> 80070057", "[flag] guid then failed name"
    }
    return put_box(m, subtype_key(), std::move(b));
}

u32 MfWinrtEncodingProperties::media_encoding(u32 slot, Marshaler& m) {
    const GuestAddr p = m.arg_ptr(1);
    switch (slot) {
        case 6:  // get_Properties: "Properties twice same"
            if (p == 0) return E_POINTER_;
            m_rt.add_ref(m, m_set_cell);
            return m.write_ptr(p, m_set_cell).is_ok() ? S_OK_ : E_POINTER_;
        case 7: {  // get_Type: fixed per class ("[flag] Type with major Audio on a video object \"Video\"")
            static constexpr std::u16string_view kTypes[] = {u"Video", u"Audio", u"Image", u"Container", u"Binary"};
            return out_hstring(m_rt, m, kTypes[static_cast<usize>(m_kind)], p);
        }
        case 8: return put_subtype(m, p);
        case 9: return get_subtype(m, p);
        default: return E_NOTIMPL_;
    }
}

u32 MfWinrtEncodingProperties::video(MfIface iface, u32 slot, Marshaler& m) {
    const GuestAddr p = m.arg_ptr(1);
    if (iface == MfIface::VideoEncodingProperties) {
        switch (slot) {
            case 6: return put_u32(m, kAvgBitrate, m.arg32(1));                      // put_Bitrate
            case 7: return direct(m, kAvgBitrate, kPvGetUInt32, p, 4);               // get_Bitrate
            case 8: return put_size_part(m, m.arg32(1), true);                      // put_Width
            case 9: return size_part(m, p, true);                                   // get_Width
            case 10: return put_size_part(m, m.arg32(1), false);                    // put_Height
            case 11: return size_part(m, p, false);                                 // get_Height
            case 12: return ratio(m, kFrameRate, p);                                // get_FrameRate
            case 13: return ratio(m, kPixelAspectRatio, p);                         // get_PixelAspectRatio
            default: return E_NOTIMPL_;
        }
    }
    if (iface == MfIface::VideoEncodingProperties2) {
        switch (slot) {
            case 6: return set_user_data(m, m.arg32(1), m.arg_ptr(2));
            case 7: return get_user_data(m, p, m.arg_ptr(2));
            case 8: return put_u32(m, kMpeg2Profile, m.arg32(1));                   // put_ProfileId (bits)
            case 9: return direct(m, kMpeg2Profile, kPvGetInt32, p, 4);             // get_ProfileId: "-1 -> 8002000a"
            default: return E_NOTIMPL_;
        }
    }
    if (iface == MfIface::VideoEncodingProperties3 && slot == 6) {
        // get_StereoscopicVideoPackingMode from MF_MT_VIDEO_3D_FORMAT: "3D_FORMAT 2 -> stereo 1", "3 -> 2", else 0.
        if (p == 0) return E_POINTER_;
        u32 f = 0;
        const u32 hr = local_u32(m, kVideo3DFormat, f);
        if (failed(hr)) return hr;
        return m.write_u32(p, f == 2 ? 1u : f == 3 ? 2u : 0u).is_ok() ? S_OK_ : E_POINTER_;
    }
    if (iface == MfIface::VideoEncodingProperties4 && slot == 6) {
        // get_SphericalVideoFrameFormat from MF_SD_VIDEO_SPHERICAL_FORMAT: absent None (0),
        // 1 (Equirectangular) Equirectangular (2), any other value Unsupported (1).
        if (p == 0) return E_POINTER_;
        (void)m.write_u32(p, 0);  // "Spherical 8002000a 0"
        GuestAddr v = 0;
        if (!m_set->lookup(m, kSphericalFormat, v) || v == 0) return S_OK_;
        u32 f = 0;
        const u32 hr = pv_scalar(m_rt, m, v, kPvGetUInt32, f);
        (void)m_rt.release(m, v);
        if (failed(hr)) return hr;
        return m.write_u32(p, f == 1 ? 2u : 1u).is_ok() ? S_OK_ : E_POINTER_;
    }
    if (iface == MfIface::VideoEncodingProperties5 && slot == 6) return copy(m, MfIface::VideoEncodingProperties, p);
    return E_NOTIMPL_;
}

u32 MfWinrtEncodingProperties::audio(MfIface iface, u32 slot, Marshaler& m) {
    const GuestAddr p = m.arg_ptr(1);
    if (iface == MfIface::AudioEncodingProperties) {
        switch (slot) {
            case 6: return put_u32(m, kAvgBytesPerSecond, m.arg32(1) / 8);  // "put_Bitrate 15 -> bytes 1"
            case 7: {  // get_Bitrate = bytes x 8 ("bytes 0x40000000 -> Bitrate 0")
                if (p == 0) return E_POINTER_;
                u32 bytes = 0;
                const u32 hr = local_u32(m, kAvgBytesPerSecond, bytes);
                if (failed(hr)) return hr;  // "audio double 5.5 Bitrate 8002000a 77"
                return m.write_u32(p, bytes * 8u).is_ok() ? S_OK_ : E_POINTER_;
            }
            case 8: {  // put_ChannelCount: the count and its speaker mask (mf_m7_winrt_fifth_probe)
                const u32 c = m.arg32(1);
                if (c == 0) return S_OK_;  // "[activated ChannelCount 0]": nothing stored
                // KSAUDIO_SPEAKER_MONO .. 7POINT1 ("ChannelCount 1 ... u32 4", "8 ... u32 1599", "9 ... u32 0").
                static constexpr u32 kMasks[] = {0, 0x4, 0x3, 0x7, 0x33, 0x37, 0x3F, 0x13F, 0x63F};
                u32 hr = put_u32(m, kNumChannels, c);
                if (!failed(hr)) hr = put_u32(m, kChannelMask, c < std::size(kMasks) ? kMasks[c] : 0);
                if (!failed(hr)) hr = update_block_alignment(m);
                return hr;
            }
            case 9: return direct(m, kNumChannels, kPvGetUInt32, p, 4);
            case 10: return put_u32(m, kSamplesPerSecond, m.arg32(1));
            case 11: return direct(m, kSamplesPerSecond, kPvGetUInt32, p, 4);
            case 12: {  // put_BitsPerSample ("ChannelCount 2 BitsPerSample 0": nothing stored)
                const u32 b = m.arg32(1);
                if (b == 0) return S_OK_;
                const u32 hr = put_u32(m, kBitsPerSample, b);
                return failed(hr) ? hr : update_block_alignment(m);
            }
            case 13: return direct(m, kBitsPerSample, kPvGetUInt32, p, 4);
            default: return E_NOTIMPL_;
        }
    }
    if (iface == MfIface::AudioEncodingProperties2 && slot == 6) {
        // get_IsSpatial: MF_MT_SPATIAL_AUDIO_DATA_PRESENT non-zero ("with SPATIAL_AUDIO_DATA_PRESENT 1 -> 1").
        if (p == 0) return E_POINTER_;
        u32 v = 0;
        const u32 hr = local_u32(m, kSpatialAudioDataPresent, v);
        if (failed(hr)) return hr;  // "IsSpatial 8002000a 77"
        return m.write_u8(p, v != 0 ? 1 : 0).is_ok() ? S_OK_ : E_POINTER_;
    }
    if (iface == MfIface::AudioEncodingProperties3 && slot == 6) return copy(m, MfIface::AudioEncodingProperties, p);
    if (iface == MfIface::AudioEncodingPropertiesWithFormatUserData) {
        if (slot == 6) return set_user_data(m, m.arg32(1), m.arg_ptr(2));
        if (slot == 7) return get_user_data(m, p, m.arg_ptr(2));
    }
    return E_NOTIMPL_;
}

u64 MfWinrtEncodingProperties::call_own(MfIface iface, u32 slot, Marshaler& m) {
    const GuestAddr p = m.arg_ptr(1);
    switch (iface) {
        case MfIface::MediaEncodingProperties: return media_encoding(slot, m);
        case MfIface::VideoEncodingProperties: case MfIface::VideoEncodingProperties2:
        case MfIface::VideoEncodingProperties3: case MfIface::VideoEncodingProperties4:
        case MfIface::VideoEncodingProperties5: return video(iface, slot, m);
        case MfIface::AudioEncodingProperties: case MfIface::AudioEncodingProperties2:
        case MfIface::AudioEncodingProperties3: case MfIface::AudioEncodingPropertiesWithFormatUserData:
            return audio(iface, slot, m);
        case MfIface::ImageEncodingProperties:
            switch (slot) {
                case 6: return put_size_part(m, m.arg32(1), true);
                case 7: return size_part(m, p, true);
                case 8: return put_size_part(m, m.arg32(1), false);
                case 9: return size_part(m, p, false);
                default: return E_NOTIMPL_;
            }
        case MfIface::ImageEncodingProperties2: return slot == 6 ? copy(m, MfIface::ImageEncodingProperties, p) : E_NOTIMPL_;
        case MfIface::ContainerEncodingProperties2:
            return slot == 6 ? copy(m, MfIface::ContainerEncodingProperties, p) : E_NOTIMPL_;
        case MfIface::TimedMetadataEncodingProperties:
            if (slot == 6) return set_user_data(m, m.arg32(1), m.arg_ptr(2));
            if (slot == 7) return get_user_data(m, p, m.arg_ptr(2));
            if (slot == 8) return copy(m, MfIface::MediaEncodingProperties, p);
            return E_NOTIMPL_;
        default: return E_NOTIMPL_;
    }
}

/// A new encoding-properties object of @p kind over a new set (one
/// reference on the object, which holds one on the set's cell).
std::shared_ptr<MfWinrtEncodingProperties> make_properties(MfRuntime& rt, Marshaler& m, Kind kind) {
    auto set = std::make_shared<MfWinrtPropertySet>(rt);
    const GuestAddr set_cell = rt.table.create(m, set, MfIface::WinrtMap);
    if (set_cell == 0) return nullptr;
    return std::make_shared<MfWinrtEncodingProperties>(rt, kind, set, set_cell);
}

/// Copy: a new object of the same class with a new set holding the same value
/// objects ("copy shares values same, maps different"), in this set's order.
u32 MfWinrtEncodingProperties::copy(Marshaler& m, MfIface iface, GuestAddr out) {
    if (out == 0) return E_POINTER_;  // "audio Copy(NULL) -> 80004003"
    auto c = make_properties(m_rt, m, m_kind);
    if (!c) return E_OUTOFMEMORY_;
    for (const MapEntry& e : m_set->snapshot(m)) (void)c->set().insert(m, e.key, e.value);
    c->guid_mode = guid_mode;
    const GuestAddr cell = m_rt.table.create(m, c, iface);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_;
    }
    return m.write_ptr(out, cell).is_ok() ? S_OK_ : E_POINTER_;
}

}  // namespace

// ---- MFCreatePropertiesFromMediaType -------------------------------------------

u32 mf_create_properties_from_media_type(MfPlatManager& mgr, Marshaler& m, GuestAddr type, GuestAddr riid,
                                         GuestAddr out) {
    // "MFCreatePropertiesFromMediaType(NULL type, IUnknown) -> 80004003",
    // "(type, IUnknown, NULL out) -> 80004003".
    if (type == 0 || out == 0) return E_POINTER_;
    (void)m.write_ptr(out, 0);
    MfRuntime& rt = mgr.runtime();
    u32 hr = S_OK_;
    auto items = MfAttributeStore::read_any(rt, m, type, hr);
    if (!items) return hr;
    const MfAttributeStore::Item* major = nullptr;
    const MfAttributeStore::Item* sub = nullptr;
    for (const auto& it : *items) {
        if (it.key == kMajorType && it.vt == kVtClsid) major = &it;
        if (it.key == kSubtype && it.vt == kVtClsid) sub = &it;
    }
    // "[Empty] -> c00d36e6", "[Video no subtype] -> c00d36e6", "major no major NV12 -> c00d36e6".
    if (!major || !sub) return MF_E_ATTRIBUTENOTFOUND_;
    Kind kind;
    if (major->guid == kMajorVideo) kind = Kind::Video;
    else if (major->guid == kMajorAudio) kind = Kind::Audio;
    else if (major->guid == kMajorImage) kind = Kind::Image;
    else if (major->guid == kMajorBinary) kind = Kind::Timed;  // "major binary custom -> ... TimedMetadataEncodingProperties"
    else return MF_E_INVALIDMEDIATYPE_;  // "major stream ASF -> c00d36b4", "major metadata custom -> c00d36b4"
    auto obj = make_properties(rt, m, kind);
    if (!obj) return E_OUTOFMEMORY_;
    bool out_of_memory = false;  // a box that could not be made fails the call
    auto put = [&](const MfGuid& key, BoxValue b) {
        const GuestAddr box = out_of_memory ? 0 : make_box(rt, m, std::move(b));
        if (box == 0) out_of_memory = true;
        else (void)obj->set().insert(m, key, box);
    };
    {  // The class's own items first ("[activated video] [0] MAJOR [1] INTERLACE 2").
        BoxValue g;
        g.type = BoxValue::T::Guid;
        g.g = major->guid;
        put(kMajorType, g);
        if (kind == Kind::Video) {
            BoxValue i;
            i.u = 2;  // MFVideoInterlace_Progressive
            put(kInterlaceMode, i);
        }
    }
    for (const auto& it : *items) {
        BoxValue b;
        switch (it.vt) {
            case kVtUi4: b.type = BoxValue::T::UInt32; b.u = it.u32v; break;
            case kVtUi8: b.type = BoxValue::T::UInt64; b.u = it.u64v; break;
            case kVtR8: b.type = BoxValue::T::Double; b.d = it.dbl; break;
            case kVtClsid: b.type = BoxValue::T::Guid; b.g = it.guid; break;
            case kVtLpwstr: b.type = BoxValue::T::String; b.s = it.str; break;
            case kVtBlob:
                if (it.blob.empty()) continue;  // "box blob 0 lookup 8000000b"
                b.type = BoxValue::T::Bytes;
                b.bytes = it.blob;
                break;
            default: continue;  // IUnknown items are dropped ("[RGB32 odd items] ... size 6")
        }
        put(it.key, std::move(b));
    }
    // Out of memory: the partly built object (and its set) is let go, *out stays NULL.
    const GuestAddr cell = out_of_memory ? 0 : rt.table.create(m, obj, MfIface::MediaEncodingProperties);
    if (cell == 0) {
        obj->on_final_release(m);
        return E_OUTOFMEMORY_;
    }
    // "MFCreatePropertiesFromMediaType(IMFAttributes) -> 80004002 null".
    hr = rt.query(m, cell, riid, out);
    (void)rt.release(m, cell);
    if (failed(hr)) (void)m.write_ptr(out, 0);
    return hr;
}

// ---- the runtime classes' own objects (mf_media_properties_factory.cpp) ------------

namespace {

Kind kind_of(MfWinrtClass c) {
    switch (c) {
        case MfWinrtClass::Video: return Kind::Video;
        case MfWinrtClass::Audio: return Kind::Audio;
        case MfWinrtClass::Image: return Kind::Image;
        case MfWinrtClass::Container: return Kind::Container;
        default: return Kind::Timed;
    }
}

}  // namespace

u32 mf_winrt_make_properties(MfRuntime& rt, Marshaler& m, MfWinrtClass cls, const std::vector<MfWinrtItem>& items,
                             MfIface iface, GuestAddr& cell) {
    cell = 0;
    auto obj = make_properties(rt, m, kind_of(cls));
    if (!obj) return E_OUTOFMEMORY_;
    for (const MfWinrtItem& it : items) {
        BoxValue b;
        switch (it.type) {
            case MfWinrtItem::T::UInt32: b.type = BoxValue::T::UInt32; b.u = it.u; break;
            case MfWinrtItem::T::UInt64: b.type = BoxValue::T::UInt64; b.u = it.u; break;
            case MfWinrtItem::T::Guid: b.type = BoxValue::T::Guid; b.g = it.g; break;
            case MfWinrtItem::T::Bytes: b.type = BoxValue::T::Bytes; b.bytes = it.bytes; break;
        }
        const GuestAddr box = make_box(rt, m, std::move(b));
        if (box == 0) {  // out of memory: the partly built object is let go
            obj->on_final_release(m);
            return E_OUTOFMEMORY_;
        }
        (void)obj->set().insert(m, it.key, box);
    }
    const GuestAddr primary = rt.table.create(m, obj, MfIface::MediaEncodingProperties);
    if (primary == 0) {
        obj->on_final_release(m);
        return E_OUTOFMEMORY_;
    }
    if (iface == MfIface::MediaEncodingProperties) {
        cell = primary;
        return S_OK_;
    }
    const GuestAddr riid = rt.task_alloc(24);
    if (riid == 0) {
        (void)rt.release(m, primary);
        return E_OUTOFMEMORY_;
    }
    (void)MfAttributeStore::write_guid(m, riid, MfObjectTable::iid(iface));
    (void)m.write_ptr(riid + 16, 0);
    const u32 hr = rt.query(m, primary, riid, riid + 16);
    cell = failed(hr) ? 0 : static_cast<GuestAddr>(m.read_ptr(riid + 16).value_or(0));
    rt.task_free(riid);
    (void)rt.release(m, primary);
    return hr;
}

u32 mf_winrt_make_property_set(MfRuntime& rt, Marshaler& m, GuestAddr& cell) {
    auto set = std::make_shared<MfWinrtPropertySet>(rt);
    cell = rt.table.create(m, set, MfIface::WinrtMap);
    return cell == 0 ? E_OUTOFMEMORY_ : S_OK_;
}

std::optional<MfWinrtSubtype> mf_winrt_subtype(MfWinrtClass cls, std::u16string_view text) {
    if (auto g = name_to_guid(kind_of(cls), text)) return MfWinrtSubtype{*g};
    if (auto g = parse_guid(text)) return MfWinrtSubtype{*g};
    return std::nullopt;
}

std::optional<std::u16string> mf_winrt_read_hstring(MfRuntime& rt, Marshaler& m, GuestAddr hs) {
    return read_hstring(rt, m, hs);
}

// ---- MFCreateMediaTypeFromProperties ---------------------------------------------

namespace {

/// One map value as a media type item (mf_m7_winrt_more_probe "rev ..." and
/// mf_m7_winrt_third_probe "key ..." rows). nullopt: dropped; *hr set on a
/// failure that fails the conversion.
std::optional<MfAttributeStore::Item> value_item(MfRuntime& rt, Marshaler& m, const MfGuid& key, GuestAddr v, u32& hr) {
    hr = S_OK_;
    MfAttributeStore::Item item;
    item.key = key;
    if (v == 0) return std::nullopt;  // "null value: ... reverse 00000000 count 1"
    u32 type = 0;
    const u32 thr = pv_scalar(rt, m, v, kPvGetType, type);
    if (failed(thr)) {  // not an IPropertyValue: kept as the object ("Inspectable ... vt 13 unk set")
        item.vt = kVtUnknown;
        item.punk = v;
        return item;
    }
    const bool u32_key = in(kU32Keys, key), u64_key = in(kU64Keys, key);
    const bool guid_key = key == kMajorType || key == kSubtype;
    // A getter that fails drops the item (as the recorded types that do not convert).
    auto fail_skip = [](u32) -> std::optional<MfAttributeStore::Item> { return std::nullopt; };
    switch (type) {
        case kPtInt32: {  // "Int32 ... vt 19 4294967293"
            i32 x = 0;
            if (failed(pv_scalar(rt, m, v, kPvGetInt32, x))) return fail_skip(0);
            item.vt = kVtUi4;
            item.u32v = static_cast<u32>(x);
            return item;
        }
        case kPtUInt32: {
            u32 x = 0;
            if (failed(pv_scalar(rt, m, v, kPvGetUInt32, x))) return fail_skip(0);
            item.vt = kVtUi4;
            item.u32v = x;
            return item;
        }
        case kPtInt64: case kPtUInt64: case kPtTimeSpan: {  // "TimeSpan ... vt 21 0x3ade68b1"
            u64 x = 0;
            const u32 slot = type == kPtInt64 ? kPvGetInt64 : type == kPtUInt64 ? kPvGetUInt64 : kPvGetTimeSpan;
            if (failed(pv_scalar(rt, m, v, slot, x))) return fail_skip(0);
            item.vt = kVtUi8;
            item.u64v = x;
            return item;
        }
        case kPtDouble: {
            double d = 0;
            if (failed(pv_scalar(rt, m, v, kPvGetDouble, d))) return fail_skip(0);
            if (u32_key || u64_key) {
                // Truncated to a signed 64-bit integer (out of range: 0x8000000000000000),
                // then narrowed: "FRAME_SIZE Double -1.5 -> 0xffffffffffffffff",
                // "Double big -> 0x8000000000000000", "INTERLACE Double big -> 0".
                const bool ok = std::isfinite(d) && d >= -std::ldexp(1.0, 63) && d < std::ldexp(1.0, 63);
                const u64 t = ok ? static_cast<u64>(static_cast<i64>(d)) : 0x8000000000000000ull;
                if (u32_key) {
                    item.vt = kVtUi4;
                    item.u32v = static_cast<u32>(t);
                } else {
                    item.vt = kVtUi8;
                    item.u64v = t;
                }
                return item;
            }
            item.vt = kVtR8;
            item.dbl = d;
            return item;
        }
        case kPtString: {
            GuestAddr hs = 0;
            const GuestAddr t = rt.task_alloc(8);
            if (t == 0) {
                hr = E_OUTOFMEMORY_;
                return std::nullopt;
            }
            (void)m.write_ptr(t, 0);
            const u32 h = pv_call(rt, m, v, kPvGetString, {t});
            hs = static_cast<GuestAddr>(m.read_ptr(t).value_or(0));
            rt.task_free(t);
            if (failed(h)) return fail_skip(h);
            auto text = read_hstring(rt, m, hs);
            if (hs && rt.services.delete_hstring) rt.services.delete_hstring(m, hs);
            if (!text) return std::nullopt;
            if (guid_key) {
                // A GUID string or a subtype name ("subtype string \"NV12\" -> ... {3231564e-...}");
                // anything else fails the call ("SUBTYPE(guid) String -> 80070057").
                std::optional<MfGuid> g = parse_guid(*text);
                for (Kind k : {Kind::Video, Kind::Audio, Kind::Image, Kind::Timed})
                    if (!g && key == kSubtype) g = name_to_guid(k, *text);
                if (!g) {
                    hr = E_INVALIDARG_;
                    return std::nullopt;
                }
                item.vt = kVtClsid;
                item.guid = *g;
                return item;
            }
            item.vt = kVtLpwstr;
            item.str = *text;
            return item;
        }
        case kPtGuid: {
            MfGuid g{};
            if (failed(pv_scalar(rt, m, v, kPvGetGuid, g))) return fail_skip(0);
            item.vt = kVtClsid;
            item.guid = g;
            return item;
        }
        case kPtUInt8Array: {  // "UInt8Array ... vt 4113 [3] 01 02 03", "empty ... [0]"
            const GuestAddr t = rt.task_alloc(16);
            if (t == 0) {
                hr = E_OUTOFMEMORY_;
                return std::nullopt;
            }
            (void)m.write_u64(t, 0);
            (void)m.write_u64(t + 8, 0);
            const u32 h = pv_call(rt, m, v, kPvGetUInt8Array, {t, t + 8});
            const u32 n = m.read_u32(t).value_or(0);
            const GuestAddr data = static_cast<GuestAddr>(m.read_ptr(t + 8).value_or(0));
            rt.task_free(t);
            if (failed(h)) return fail_skip(h);
            item.vt = kVtBlob;
            item.blob.resize(n);
            if (n != 0 && data != 0) (void)m.memory().read_bytes(data, item.blob.data(), n);
            if (data != 0) rt.task_free(data);
            return item;
        }
        default: return std::nullopt;  // Empty, UInt8, Int16, UInt16, Single, Char16, Boolean, DateTime, Point...
    }
}

}  // namespace

u32 mf_media_type_from_property_map(MfPlatManager& mgr, Marshaler& m, GuestAddr map, GuestAddr out) {
    MfRuntime& rt = mgr.runtime();
    // IIterable<IKeyValuePair<Guid, Object>> of the map, then First / HasCurrent /
    // Current / Key / Value / MoveNext through the guest vtables.
    const GuestAddr t = rt.task_alloc(16 + 8 * 4 + 16);
    if (t == 0) {
        (void)rt.release(m, map);
        return E_OUTOFMEMORY_;
    }
    const GuestAddr p_iter = t + 16, p_cur = t + 24, p_pair = t + 32, p_val = t + 40, p_key = t + 48;
    (void)MfAttributeStore::write_guid(m, t, MfObjectTable::iid(MfIface::WinrtIterable));
    (void)m.write_ptr(p_iter, 0);
    u32 hr = rt.query(m, map, t, p_iter);
    const GuestAddr iterable = static_cast<GuestAddr>(m.read_ptr(p_iter).value_or(0));
    (void)rt.release(m, map);
    if (failed(hr) || iterable == 0) {
        rt.task_free(t);
        return failed(hr) ? hr : E_NOINTERFACE_;
    }
    (void)m.write_ptr(p_cur, 0);
    {
        const u64 a[2] = {iterable, p_cur};
        hr = rt.call(m, iterable, 6, a, 2);  // First
    }
    (void)rt.release(m, iterable);
    const GuestAddr iter = static_cast<GuestAddr>(m.read_ptr(p_cur).value_or(0));
    if (failed(hr) || iter == 0) {
        rt.task_free(t);
        return failed(hr) ? hr : E_POINTER_;
    }
    std::vector<MfAttributeStore::Item> items;
    while (true) {
        (void)m.write_u32(p_pair, 0);
        const u64 h[2] = {iter, p_pair};
        if (failed(rt.call(m, iter, 7, h, 2)) || (m.read_u8(p_pair).value_or(0) == 0)) break;  // get_HasCurrent
        (void)m.write_ptr(p_pair, 0);
        const u64 c[2] = {iter, p_pair};
        hr = rt.call(m, iter, 6, c, 2);  // get_Current
        const GuestAddr pair = static_cast<GuestAddr>(m.read_ptr(p_pair).value_or(0));
        if (failed(hr) || pair == 0) break;
        const u64 k[2] = {pair, p_key};
        MfGuid key{};
        const u32 kh = rt.call(m, pair, 6, k, 2);  // get_Key
        (void)MfAttributeStore::read_guid(m, p_key, key);
        (void)m.write_ptr(p_val, 0);
        const u64 vv[2] = {pair, p_val};
        const u32 vh = rt.call(m, pair, 7, vv, 2);  // get_Value
        const GuestAddr value = static_cast<GuestAddr>(m.read_ptr(p_val).value_or(0));
        (void)rt.release(m, pair);
        u32 ih = S_OK_;
        if (!failed(kh) && !failed(vh)) {
            if (auto item = value_item(rt, m, key, value, ih)) items.push_back(std::move(*item));
        }
        if (value) {
            // A VT_UNKNOWN item is AddRef'd by the store below; this reference is ours.
            if (!items.empty() && items.back().vt == kVtUnknown && items.back().punk == value) {
                // kept until the store takes its own
            } else {
                (void)rt.release(m, value);
            }
        }
        if (failed(ih)) {
            hr = ih;
            break;
        }
        (void)m.write_u8(p_pair, 0);
        const u64 n[2] = {iter, p_pair};
        if (failed(rt.call(m, iter, 8, n, 2))) break;  // MoveNext
        hr = S_OK_;
    }
    (void)rt.release(m, iter);
    rt.task_free(t);
    auto release_unknowns = [&] {
        for (auto& it : items)
            if (it.vt == kVtUnknown && it.punk) (void)rt.release(m, it.punk);
    };
    if (failed(hr)) {
        release_unknowns();
        return hr;
    }
    auto type = std::make_shared<MfMediaTypeObject>(rt);
    for (const auto& it : items) type->attrs.set(m, it);
    release_unknowns();
    return mgr.publish(m, type, MfIface::MediaType, out);
}

}  // namespace vitreo::winapi::mfplat
