// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_reader_stream.hpp
/// @brief one stream of the Source Reader: its selection, native and current
/// types, the transform chain that turns the native format into the current
/// one, and the queues between the source, the chain and ReadSample.
///
/// Contract sources: Learn "Source Reader" (streams, native / current
/// media types, decoders and the video processor the reader inserts),
/// IMFSourceReader::ReadSample (flags), IMFSourceReaderEx
/// (AddTransformForStream / GetTransformForStream: the transforms listed).
///
/// Ownership: every GuestAddr is one reference the stream holds. Fields
/// under "source side" are guarded by the reader's data mutex (the source's
/// serial queue writes them); the rest belong to the reader's pump.

#pragma once

#include <optional>

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"

#include <deque>
#include <memory>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mfreadwrite {

/// One transform of a stream's chain.
struct MfReaderNode {
    GuestAddr transform{0};  ///< IMFTransform, one reference
    std::shared_ptr<MftDriver> driver;
    MfGuid category{};       ///< MFT_CATEGORY_* the reader reports for it
    /// Listed by GetTransformForStream / GetServiceForStream. The video
    /// processor the reader adds for ENABLE_VIDEO_PROCESSING is not
    /// (recorded "RGB32+VP transforms: count=1 [MFT_CATEGORY_VIDEO_DECODER/...]").
    bool listed{true};
    bool started{false};
    bool fed{false};  ///< has input since the last drain / flush
    i64 in_duration{0};  ///< duration of the last input (sizes an audio output buffer)
    /// A decoder's output buffers keep the size of the first one the reader
    /// made for it (mf_m5_fix_probe "aac_lc48.aac Float read 0..3 ... max=376840"
    /// for inputs of 9813318 and 2986662 hns): the input duration it used.
    std::optional<i64> buffer_duration;
};

/// What ReadSample hands back for one stream.
struct MfReaderOutput {
    u32 hr{0};
    u32 flags{0};
    i64 time{0};
    GuestAddr sample{0};  ///< one reference (0: none)
    u64 seq{0};           ///< production order across the reader's streams
};

struct MfReaderStream {
    u32 index{0};
    u32 sd_id{0};
    GuestAddr sd{0};
    MfGuid major{};
    bool selected{false};
    bool initially_selected{false};
    std::vector<GuestAddr> native;  ///< the stream descriptor's types (references)
    GuestAddr native_current{0};    ///< the native type in use (reference)
    GuestAddr current{0};           ///< the reader's output type (reference)
    std::vector<MfReaderNode> chain;

    // ---- source side (reader data mutex) ----------------------------------
    std::deque<GuestAddr> inbox;  ///< source samples not yet fed (references)
    bool source_ended{false};     ///< MEEndOfStream since the last start
    u32 outstanding{0};           ///< RequestSample calls not yet answered
    bool awaiting_seek{false};    ///< after a reposition: samples before MEStreamSeeked are the old position's
    bool stream_started{false};   ///< MEStreamStarted / MEStreamSeeked since the last start
    u32 requests_total{0};

    // ---- pump side ------------------------------------------------------------
    std::deque<MfReaderOutput> outputs;
    bool end_queued{false};       ///< ENDOFSTREAM queued or delivered
    bool type_changed{false};     ///< the next output carries CURRENTMEDIATYPECHANGED
    bool need_key{false};         ///< after a decoder flush: drop input until a clean point
    i64 next_time{0};             ///< decode-order time of the next source sample
};

}  // namespace vitreo::winapi::mfreadwrite
