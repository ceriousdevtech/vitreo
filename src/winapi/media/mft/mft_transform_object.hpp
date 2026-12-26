// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_transform_object.hpp
/// @brief The IMFTransform face every built-in decoder MFT shares: slot
/// dispatch for IMFTransform 3..25, the argument rules that are the same
/// for every decoder (stream ids, NULL out-parameters, buffer counts), the
/// MFT_INPUT_STREAM_INFO / MFT_OUTPUT_STREAM_INFO writes, and the companion
/// interface cells. Everything a decoder decides itself is a virtual hook.
///
/// Contract sources: Learn IMFTransform (every method page: stream
/// identifiers, MF_E_INVALIDSTREAMNUMBER, E_POINTER), "Basic MFT
/// Processing Model"; mftransform.h (vtable, structure layouts:
/// MFT_INPUT_STREAM_INFO 24 bytes, MFT_OUTPUT_STREAM_INFO 12 bytes,
/// MFT_OUTPUT_DATA_BUFFER 32 bytes on x64 / 16 on x86); the recorded rows
/// "<C> identity" (stream shape), "<C> state machine" and "<C> args" of
/// mf_video_mft_probe / mf_audio_mft_probe, which fix the order of the
/// checks below.
///
/// Check order (rows): a stream id other than 0 is MF_E_INVALIDSTREAMNUMBER
/// before anything else ("args ProcessInput stream 1 -> c00d36b3"); a NULL
/// out-parameter is E_POINTER; ProcessOutput with cOutputBufferCount != 1
/// is E_INVALIDARG ("args ProcessOutput count 0/2 -> 80070057"); every
/// other result is the decoder's hook.
///
/// Threading: the base holds no lock; hooks own their state locking and
/// make guest calls with no MF lock held.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <optional>
#include <vector>

namespace vitreo::winapi::inline mft {

struct MftInputStreamInfo {
    i64 max_latency{0};
    u32 flags{0}, size{0}, lookahead{0}, alignment{0};
};
struct MftOutputStreamInfo {
    u32 flags{0}, size{0}, alignment{0};
};

/// One MFT_OUTPUT_DATA_BUFFER as the caller passed it.
struct MftOutputBuffer {
    GuestAddr at{0};       // the structure (for writing dwStatus / pEvents)
    u32 stream_id{0};
    GuestAddr sample{0};
    u32 status{0};
    GuestAddr events{0};
};

class MfTransformObject : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::Transform;
    explicit MfTransformObject(MfRuntime& rt) : m_rt(rt) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) final;

protected:
    /// Interfaces answered besides IUnknown / IMFTransform (identity rows).
    [[nodiscard]] virtual const std::vector<MfIface>& companions() const = 0;
    /// Slots >= 3 of a companion cell.
    [[nodiscard]] virtual u64 call_companion(MfIface iface, u32 slot, Marshaler& m) = 0;
    /// GetStreamLimits / GetStreamCount / GetStreamIDs / DeleteInputStream /
    /// AddInputStreams for a transform whose stream shape is not the fixed
    /// one-in-one-out one (the video processor); nullopt keeps the base rows.
    [[nodiscard]] virtual std::optional<u64> call_stream_shape(u32 slot, Marshaler& m) {
        (void)slot;
        (void)m;
        return std::nullopt;
    }

    [[nodiscard]] virtual u32 get_input_stream_info(Marshaler& m, MftInputStreamInfo& out) = 0;
    [[nodiscard]] virtual u32 get_output_stream_info(Marshaler& m, MftOutputStreamInfo& out) = 0;
    [[nodiscard]] virtual u32 get_attributes(Marshaler& m, GuestAddr out) = 0;
    [[nodiscard]] virtual u32 get_output_stream_attributes(Marshaler& m, GuestAddr out) = 0;
    [[nodiscard]] virtual u32 get_available_type(Marshaler& m, bool input, u32 index, GuestAddr out) = 0;
    [[nodiscard]] virtual u32 set_type(Marshaler& m, bool input, GuestAddr type, u32 flags) = 0;
    [[nodiscard]] virtual u32 get_current_type(Marshaler& m, bool input, GuestAddr out) = 0;
    [[nodiscard]] virtual u32 get_input_status(Marshaler& m, GuestAddr flags) = 0;
    [[nodiscard]] virtual u32 get_output_status(Marshaler& m, GuestAddr flags) = 0;
    [[nodiscard]] virtual u32 set_output_bounds(i64 lower, i64 upper) = 0;
    [[nodiscard]] virtual u32 process_event(Marshaler& m, GuestAddr event) = 0;
    [[nodiscard]] virtual u32 process_message(Marshaler& m, u32 message, u64 param) = 0;
    [[nodiscard]] virtual u32 process_input(Marshaler& m, GuestAddr sample, u32 flags) = 0;
    /// @p buffer: the single MFT_OUTPUT_DATA_BUFFER (already read); @p status
    /// the pdwStatus pointer as passed (may be 0). The hook writes dwStatus /
    /// pEvents back through write_output_buffer.
    [[nodiscard]] virtual u32 process_output(Marshaler& m, u32 flags, MftOutputBuffer& buffer, GuestAddr status) = 0;

    /// Writes dwStatus and pEvents of @p b back to the guest structure.
    void write_output_buffer(Marshaler& m, const MftOutputBuffer& b) const;
    [[nodiscard]] MfRuntime& rt() const { return m_rt; }

private:
    [[nodiscard]] u64 call_transform(u32 slot, Marshaler& m);
    MfRuntime& m_rt;
};

/// A 64-bit by-value argument at position @p i: one slot on x64, two (low,
/// high) on x86.
[[nodiscard]] i64 mft_arg_i64(Marshaler& m, usize i);

}  // namespace vitreo::winapi::mft
