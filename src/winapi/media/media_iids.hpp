// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file media_iids.hpp
/// @brief Media Foundation interface IDs the media DLLs and their tests share.

#include <vitreo/guid.hpp>

namespace vitreo::winapi::inline media {

/// IID_IMFAttributes {2CD2D921-C447-44A7-A13C-4ADABFC247E3} (mfobjects.h).
inline constexpr vitreo::Guid kIID_IMFAttributes{0x2CD2D921, 0xC447, 0x44A7, {0xA1, 0x3C, 0x4A, 0xDA, 0xBF, 0xC2, 0x47, 0xE3}};

/// IID_IMFSample {C40A00F2-B93A-4D80-AE8C-5A1C634F58E4} (mfobjects.h).
inline constexpr vitreo::Guid kIID_IMFSample{0xC40A00F2, 0xB93A, 0x4D80, {0xAE, 0x8C, 0x5A, 0x1C, 0x63, 0x4F, 0x58, 0xE4}};

/// IID_IMFAsyncCallback {A27003CF-2354-4F2A-8D6A-AB7CFF15437E} (mfobjects.h).
inline constexpr vitreo::Guid kIID_IMFAsyncCallback{0xA27003CF, 0x2354, 0x4F2A, {0x8D, 0x6A, 0xAB, 0x7C, 0xFF, 0x15, 0x43, 0x7E}};

/// IID_IMFMediaEventGenerator {2CD0BD52-BCD5-4B89-B62C-EADC0C031E7D} (mfobjects.h).
inline constexpr vitreo::Guid kIID_IMFMediaEventGenerator{0x2CD0BD52, 0xBCD5, 0x4B89, {0xB6, 0x2C, 0xEA, 0xDC, 0x0C, 0x03, 0x1E, 0x7D}};

/// IID_IMFGetService {FA993888-4383-415A-A930-DD472A8CF6F7} (mfidl.h).
inline constexpr vitreo::Guid kIID_IMFGetService{0xFA993888, 0x4383, 0x415A, {0xA9, 0x30, 0xDD, 0x47, 0x2A, 0x8C, 0xF6, 0xF7}};

/// IID_IMFShutdown {97EC2EA4-0E42-4937-97AC-9D6D328824E1} (mfidl.h).
inline constexpr vitreo::Guid kIID_IMFShutdown{0x97EC2EA4, 0x0E42, 0x4937, {0x97, 0xAC, 0x9D, 0x6D, 0x32, 0x88, 0x24, 0xE1}};

/// IID_IMFTransform {BF94C121-5B05-4E6F-8000-BA598961414D} (mftransform.h).
inline constexpr vitreo::Guid kIID_IMFTransform{0xBF94C121, 0x5B05, 0x4E6F, {0x80, 0x00, 0xBA, 0x59, 0x89, 0x61, 0x41, 0x4D}};

} // namespace vitreo::winapi::media
