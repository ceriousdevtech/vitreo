// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_constants.hpp
/// @brief IMFTransform / IMediaObject constants the MFT host driver and the
/// built-in decoder MFTs share. Values from the Windows SDK 10.0.26100
/// headers: mftransform.h (MFT_MESSAGE_TYPE, _MFT_INPUT_STREAM_INFO_FLAGS,
/// _MFT_OUTPUT_STREAM_INFO_FLAGS, _MFT_*_STATUS_FLAGS, _MFT_SET_TYPE_FLAGS,
/// _MFT_PROCESS_OUTPUT_FLAGS / _STATUS, _MFT_OUTPUT_DATA_BUFFER_FLAGS,
/// _MFT_DRAIN_TYPE), mediaobj.h (_DMO_* flags), mferror.h, mediaerr.h
/// (DMO_E_*), vfwmsgs.h (VFW_E_CODECAPI_*), dxva2api.h (DXVA2_E_*),
/// mfobjects.h (MF_QUALITY_DROP_MODE, MF_QUALITY_LEVEL), wtypes.h (VARENUM).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mft_messages.hpp"

namespace vitreo::winapi::inline mft {

using vitreo::winapi::mfplat::kMftMessageCommandFlush;
using vitreo::winapi::mfplat::kMftMessageCommandDrain;
using vitreo::winapi::mfplat::kMftMessageSetD3DManager;
using vitreo::winapi::mfplat::kMftMessageDropSamples;
using vitreo::winapi::mfplat::kMftMessageCommandTick;
using vitreo::winapi::mfplat::kMftMessageNotifyBeginStreaming;
using vitreo::winapi::mfplat::kMftMessageNotifyEndStreaming;
using vitreo::winapi::mfplat::kMftMessageNotifyEndOfStream;
using vitreo::winapi::mfplat::kMftMessageNotifyStartOfStream;
using vitreo::winapi::mfplat::kMftMessageNotifyReleaseResources;
using vitreo::winapi::mfplat::kMftMessageNotifyReacquireResources;
using vitreo::winapi::mfplat::kMftMessageNotifyEvent;
using vitreo::winapi::mfplat::kMftMessageCommandSetOutputStreamState;
using vitreo::winapi::mfplat::kMftMessageCommandFlushOutputStream;
using vitreo::winapi::mfplat::kMftMessageCommandMarker;

/// _MFT_INPUT_STREAM_INFO_FLAGS.
inline constexpr u32 kMftInputStreamWholeSamples = 0x1;
inline constexpr u32 kMftInputStreamSingleSamplePerBuffer = 0x2;
inline constexpr u32 kMftInputStreamFixedSampleSize = 0x4;
inline constexpr u32 kMftInputStreamHoldsBuffers = 0x8;
inline constexpr u32 kMftInputStreamDoesNotAddRef = 0x100;
inline constexpr u32 kMftInputStreamRemovable = 0x200;
inline constexpr u32 kMftInputStreamOptional = 0x400;
inline constexpr u32 kMftInputStreamProcessesInPlace = 0x800;

/// _MFT_OUTPUT_STREAM_INFO_FLAGS.
inline constexpr u32 kMftOutputStreamWholeSamples = 0x1;
inline constexpr u32 kMftOutputStreamSingleSamplePerBuffer = 0x2;
inline constexpr u32 kMftOutputStreamFixedSampleSize = 0x4;
inline constexpr u32 kMftOutputStreamDiscardable = 0x8;
inline constexpr u32 kMftOutputStreamOptional = 0x10;
inline constexpr u32 kMftOutputStreamProvidesSamples = 0x100;
inline constexpr u32 kMftOutputStreamCanProvideSamples = 0x200;
inline constexpr u32 kMftOutputStreamLazyRead = 0x400;
inline constexpr u32 kMftOutputStreamRemovable = 0x800;

/// _MFT_INPUT_STATUS_FLAGS / _MFT_OUTPUT_STATUS_FLAGS.
inline constexpr u32 kMftInputStatusAcceptData = 0x1;
inline constexpr u32 kMftOutputStatusSampleReady = 0x1;

/// _MFT_SET_TYPE_FLAGS.
inline constexpr u32 kMftSetTypeTestOnly = 0x1;

/// _MFT_PROCESS_OUTPUT_FLAGS / _MFT_PROCESS_OUTPUT_STATUS.
inline constexpr u32 kMftProcessOutputDiscardWhenNoBuffer = 0x1;
inline constexpr u32 kMftProcessOutputRegenerateLastOutput = 0x2;
inline constexpr u32 kMftProcessOutputStatusNewStreams = 0x100;

/// _MFT_OUTPUT_DATA_BUFFER_FLAGS.
inline constexpr u32 kMftOutputDataBufferIncomplete = 0x1000000;
inline constexpr u32 kMftOutputDataBufferFormatChange = 0x100;
inline constexpr u32 kMftOutputDataBufferStreamEnd = 0x200;
inline constexpr u32 kMftOutputDataBufferNoSample = 0x300;

/// _MFT_DRAIN_TYPE.
inline constexpr u32 kMftDrainProduceTails = 0;
inline constexpr u32 kMftDrainNoTails = 0x1;

/// mediaobj.h _DMO_* flags.
inline constexpr u32 kDmoInputDataBufferSyncPoint = 0x1;
inline constexpr u32 kDmoInputDataBufferTime = 0x2;
inline constexpr u32 kDmoInputDataBufferTimeLength = 0x4;
inline constexpr u32 kDmoInputDataBufferDiscontinuity = 0x8;
inline constexpr u32 kDmoOutputDataBufferSyncPoint = 0x1;
inline constexpr u32 kDmoOutputDataBufferTime = 0x2;
inline constexpr u32 kDmoOutputDataBufferTimeLength = 0x4;
inline constexpr u32 kDmoOutputDataBufferDiscontinuity = 0x8;
inline constexpr u32 kDmoOutputDataBufferIncomplete = 0x1000000;
inline constexpr u32 kDmoInputStatusAcceptData = 0x1;
inline constexpr u32 kDmoInputStreamWholeSamples = 0x1;
inline constexpr u32 kDmoInputStreamSingleSamplePerBuffer = 0x2;
inline constexpr u32 kDmoInputStreamFixedSampleSize = 0x4;
inline constexpr u32 kDmoInputStreamHoldsBuffers = 0x8;
inline constexpr u32 kDmoOutputStreamWholeSamples = 0x1;
inline constexpr u32 kDmoOutputStreamSingleSamplePerBuffer = 0x2;
inline constexpr u32 kDmoOutputStreamFixedSampleSize = 0x4;
inline constexpr u32 kDmoOutputStreamDiscardable = 0x8;
inline constexpr u32 kDmoOutputStreamOptional = 0x10;
inline constexpr u32 kDmoSetTypeTestOnly = 0x1;
inline constexpr u32 kDmoSetTypeClear = 0x2;
inline constexpr u32 kDmoProcessOutputDiscardWhenNoBuffer = 0x1;

/// mferror.h.
inline constexpr u32 kMfEBufferTooSmall = 0xC00D36B1u;
inline constexpr u32 kMfEInvalidStreamNumber = 0xC00D36B3u;
inline constexpr u32 kMfEInvalidMediaType = 0xC00D36B4u;
inline constexpr u32 kMfENotAccepting = 0xC00D36B5u;
inline constexpr u32 kMfENoMoreTypes = 0xC00D36B9u;
inline constexpr u32 kMfEUnsupportedService = 0xC00D36BAu;
inline constexpr u32 kMfEInvalidType = 0xC00D36BDu;
inline constexpr u32 kMfENoSampleTimestamp = 0xC00D36C8u;
inline constexpr u32 kMfENoSampleDuration = 0xC00D36C9u;
inline constexpr u32 kMfEAttributeNotFound = 0xC00D36E6u;
inline constexpr u32 kMfEShutdown = 0xC00D3E85u;
inline constexpr u32 kMfETransformTypeNotSet = 0xC00D6D60u;
inline constexpr u32 kMfETransformStreamChange = 0xC00D6D61u;
inline constexpr u32 kMfETransformProfileMissing = 0xC00D6D63u;
inline constexpr u32 kMfETransformPropertyPidNotRecognized = 0xC00D6D66u;
inline constexpr u32 kMfETransformNeedMoreInput = 0xC00D6D72u;
inline constexpr u32 kMfETransformCannotChangeMediatypeWhileProcessing = 0xC00D6D74u;
inline constexpr u32 kMfEUnsupportedD3DType = 0xC00D6D76u;
inline constexpr u32 kMfEDropTimeNotSupported = 0xC00DA02Au;

/// mediaerr.h.
inline constexpr u32 kDmoEInvalidStreamIndex = 0x80040201u;
inline constexpr u32 kDmoEInvalidType = 0x80040202u;
inline constexpr u32 kDmoETypeNotSet = 0x80040203u;
inline constexpr u32 kDmoENotAccepting = 0x80040204u;
inline constexpr u32 kDmoETypeNotAccepted = 0x80040205u;
inline constexpr u32 kDmoENoMoreItems = 0x80040206u;

/// vfwmsgs.h.
inline constexpr u32 kVfwECodecApiLinearRange = 0x80040310u;
inline constexpr u32 kVfwECodecApiEnumerated = 0x80040311u;
inline constexpr u32 kVfwECodecApiNoDefault = 0x80040313u;
inline constexpr u32 kVfwECodecApiNoCurrentValue = 0x80040314u;

/// dxva2api.h.
inline constexpr u32 kDxva2ENotInitialized = 0x80041000u;
inline constexpr u32 kDxva2ENewVideoDevice = 0x80041001u;
inline constexpr u32 kDxva2EVideoDeviceLocked = 0x80041002u;
inline constexpr u32 kDxva2ENotAvailable = 0x80041003u;

/// winerror.h generic HRESULTs the MFTs return.
inline constexpr u32 kSOk = 0x0u;
inline constexpr u32 kSFalse = 0x1u;
inline constexpr u32 kENotImpl = 0x80004001u;
inline constexpr u32 kENoInterface = 0x80004002u;
inline constexpr u32 kEPointer = 0x80004003u;
inline constexpr u32 kEFail = 0x80004005u;
inline constexpr u32 kEUnexpected = 0x8000FFFFu;
inline constexpr u32 kEInvalidArg = 0x80070057u;
inline constexpr u32 kEOutOfMemory = 0x8007000Eu;

/// VARENUM (wtypes.h) values the decoders' ICodecAPI uses beyond the
/// PROPVARIANT set of mf_attribute_store.hpp (kVtEmpty, kVtUi4, kVtUi8).
inline constexpr u16 kVtI4 = 3;
inline constexpr u16 kVtBool = 11;

/// MF_QUALITY_DROP_MODE / MF_QUALITY_LEVEL (mfidl.h): 0 .. 5.
inline constexpr u32 kMfDropModeMax = 5;
inline constexpr u32 kMfQualityLevelMax = 5;

/// Guest structure sizes (mftransform.h / mediaobj.h, both ABIs).
inline constexpr u32 kMftInputStreamInfoBytes = 24;
inline constexpr u32 kMftOutputStreamInfoBytes = 12;
[[nodiscard]] inline constexpr u32 mft_output_data_buffer_bytes(bool is64) { return is64 ? 32 : 16; }
[[nodiscard]] inline constexpr u32 dmo_output_data_buffer_bytes(bool is64) { return is64 ? 32 : 24; }

}  // namespace vitreo::winapi::mft
