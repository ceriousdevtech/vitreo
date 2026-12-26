// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file mft_messages.hpp
/// @brief Message values shared by IMFTransform callers and implementations.

#include <vitreo/types.hpp>

namespace vitreo::winapi::inline mfplat {

/// MFT_MESSAGE_TYPE, every value.
inline constexpr u32 kMftMessageCommandFlush = 0x0;
inline constexpr u32 kMftMessageCommandDrain = 0x1;
inline constexpr u32 kMftMessageSetD3DManager = 0x2;
inline constexpr u32 kMftMessageDropSamples = 0x3;
inline constexpr u32 kMftMessageCommandTick = 0x4;
inline constexpr u32 kMftMessageNotifyBeginStreaming = 0x10000000;
inline constexpr u32 kMftMessageNotifyEndStreaming = 0x10000001;
inline constexpr u32 kMftMessageNotifyEndOfStream = 0x10000002;
inline constexpr u32 kMftMessageNotifyStartOfStream = 0x10000003;
inline constexpr u32 kMftMessageNotifyReleaseResources = 0x10000004;
inline constexpr u32 kMftMessageNotifyReacquireResources = 0x10000005;
inline constexpr u32 kMftMessageNotifyEvent = 0x10000006;
inline constexpr u32 kMftMessageCommandSetOutputStreamState = 0x10000007;
inline constexpr u32 kMftMessageCommandFlushOutputStream = 0x10000008;
inline constexpr u32 kMftMessageCommandMarker = 0x20000000;

} // namespace vitreo::winapi::mfplat
