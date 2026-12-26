// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_sample_copier.hpp
/// @brief mf.dll's sample copier MFT (MFCreateSampleCopierMFT): one input and
/// one output stream of the same type; each input sample is copied into the
/// caller's output sample.
///
/// Contract sources: Learn MFCreateSampleCopierMFT ("copies data from input
/// samples to output samples without modifying the data"), IMFTransform
/// (each method page), "Basic MFT Processing Model", IMFAttributes::
/// CopyAllItems (the destination's items are replaced), IMFSample;
/// mftransform.h, mferror.h; and every value Learn leaves open from the
/// winoracle recording mf_m6_session_probe{64,32}.expected section
/// == Sample copier (rows cited in the .cpp). The recorded rules:
///  - QI answers IMFTransform only; GetAttributes is a store holding
///    MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE = 1; stream attributes, stream ids,
///    adding / deleting streams, SetOutputBounds and ProcessEvent E_NOTIMPL;
///    GetStreamLimits / GetStreamCount accept NULL out-parameters.
///  - Input available types: [0] major Video, [1] major Audio, nothing
///    more. Output available type [0] is the input type, once one is set.
///  - SetInputType stores the type even when it then fails: the stream size
///    is recomputed (audio: MF_MT_AUDIO_BLOCK_ALIGNMENT; then the subtype
///    and MF_MT_FRAME_SIZE are required, MF_E_ATTRIBUTENOTFOUND otherwise,
///    and MFCalculateImageSize gives the size or its E_INVALIDARG), so
///    every audio type is stored and refused. A new input type clears the
///    output type; with a sample held, the next ProcessOutput reports
///    MF_E_TRANSFORM_STREAM_CHANGE with MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE
///    until an output type is set. TEST_ONLY on the input checks nothing.
///  - SetOutputType (TEST_ONLY too) compares with the input type when one
///    is set: IsEqual's E_INVALIDARG is returned, and without MAJOR_TYPES
///    and FORMAT_DATA it is MF_E_INVALIDMEDIATYPE; then the type is stored
///    and its size computed as for the input. The output size is kept when
///    the output type is cleared.
///  - One input sample is held (the object itself, AddRef'd). ProcessOutput
///    copies the input's buffers contiguously into the output sample's
///    first buffer (its maximum must hold them: MF_E_UNEXPECTED otherwise;
///    an input without buffers is E_INVALIDARG; both keep the input); an
///    output sample without buffers gets no data. Then the input's time and
///    duration when set, its flags, and its attributes (CopyAllItems). The
///    pdwStatus out-parameter is never written. Every message succeeds;
///    COMMAND_FLUSH drops the held sample, DRAIN does nothing.
///
/// Deviation: a NULL MFT_OUTPUT_DATA_BUFFER::pSample while a sample is held
/// faults inside Windows' copier ("ProcessOutput(NULL sample) holding input:
/// exception c0000005"); Vitreo returns E_POINTER.
///
/// Threading: m_mu guards the state; guest calls are made with it released.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mft/mft_transform_object.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"

#include <mutex>
#include <optional>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

class MfSampleCopierMft final : public MfTransformObject {
public:
    static constexpr MfKind kKind = MfKind::SampleCopier;
    explicit MfSampleCopierMft(MfPlatManager& mgr);
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfTransformObject::is_kind(k); }
    void on_final_release(Marshaler& m) override;

protected:
    [[nodiscard]] const std::vector<MfIface>& companions() const override;
    [[nodiscard]] u64 call_companion(MfIface iface, u32 slot, Marshaler& m) override;
    [[nodiscard]] std::optional<u64> call_stream_shape(u32 slot, Marshaler& m) override;
    [[nodiscard]] u32 get_input_stream_info(Marshaler& m, MftInputStreamInfo& out) override;
    [[nodiscard]] u32 get_output_stream_info(Marshaler& m, MftOutputStreamInfo& out) override;
    [[nodiscard]] u32 get_attributes(Marshaler& m, GuestAddr out) override;
    [[nodiscard]] u32 get_output_stream_attributes(Marshaler& m, GuestAddr out) override;
    [[nodiscard]] u32 get_available_type(Marshaler& m, bool input, u32 index, GuestAddr out) override;
    [[nodiscard]] u32 set_type(Marshaler& m, bool input, GuestAddr type, u32 flags) override;
    [[nodiscard]] u32 get_current_type(Marshaler& m, bool input, GuestAddr out) override;
    [[nodiscard]] u32 get_input_status(Marshaler& m, GuestAddr flags) override;
    [[nodiscard]] u32 get_output_status(Marshaler& m, GuestAddr flags) override;
    [[nodiscard]] u32 set_output_bounds(i64 lower, i64 upper) override;
    [[nodiscard]] u32 process_event(Marshaler& m, GuestAddr event) override;
    [[nodiscard]] u32 process_message(Marshaler& m, u32 message, u64 param) override;
    [[nodiscard]] u32 process_input(Marshaler& m, GuestAddr sample, u32 flags) override;
    [[nodiscard]] u32 process_output(Marshaler& m, u32 flags, MftOutputBuffer& buffer, GuestAddr status) override;

private:
    [[nodiscard]] u32 publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out);
    /// Copies the held @p in into @p out (data, times, flags, attributes).
    [[nodiscard]] u32 copy_sample(Marshaler& m, GuestAddr in, GuestAddr out);

    MfPlatManager& m_mgr;
    mutable std::mutex m_mu;
    std::optional<mfconv::Items> m_in, m_out;
    u32 m_in_size{0}, m_out_size{0};
    GuestAddr m_held{0};          ///< the held input sample (one reference)
    bool m_stream_change{false};  ///< input retyped while a sample was held
    bool m_taken{false};          ///< ProcessOutput holds the input's reference
    std::shared_ptr<MfAttributeObject> m_attrs;
    GuestAddr m_attrs_cell{0};
};

/// MFCreateSampleCopierMFT(ppCopierMFT): NULL is E_POINTER.
[[nodiscard]] u32 mf_create_sample_copier(MfPlatManager& mgr, Marshaler& m, GuestAddr out);

}  // namespace vitreo::winapi::mf
