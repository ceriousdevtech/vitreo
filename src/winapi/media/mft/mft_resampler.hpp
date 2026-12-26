// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_resampler.hpp
/// @brief The Audio Resampler DSP (CLSID_CResamplerMediaObject): one object
/// answering IMFTransform, IMediaObject, IPropertyStore and
/// IWMResamplerProps over one type state and one streaming core
/// ("Resampler IMediaObject identity -> 00000000 same", "Resampler shared
/// state: ... same"), converting PCM / float audio between sample rates,
/// channel layouts and sample formats on media::IPcmConverter.
///
/// Contract sources: Learn "Audio Resampler DSP" (input and output types:
/// MFAudioFormat_PCM / _Float; MFPKEY_WMRESAMP_FILTERQUALITY,
/// MFPKEY_WMRESAMP_CHANNELMTX, MFPKEY_WMRESAMP_LOWPASS_BANDWIDTH),
/// IWMResamplerProps (SetHalfFilterLength, SetUserChannelMtx), IMFTransform
/// and IMediaObject method pages, "Basic MFT Processing Model"; SDK
/// 10.0.26100 wmcodecdsp.h (IWMResamplerProps vtable, ChMtxType = float, the
/// MFPKEY_WMRESAMP_* keys {af1adc73-a210-4b05-966e-5491cff48b1d} pid 1..3),
/// mftransform.h, mediaobj.h, mferror.h (MF_E_TRANSFORM_PROPERTY_VARIANT_
/// TYPE_WRONG c00d6d67, _VALUE_OUT_OF_RANGE c00d6d6b); and every
/// behaviour Learn leaves open from tests/oracle_data/
/// mf_m5_converter_probe{64,32}.expected "== Resampler identity / types /
/// conversions / streaming / DMO / props" (cited in the .cpp).
///
/// Streaming (rows "Resampler <tag> ..."): ProcessInput takes one sample and
/// refuses the next (MF_E_NOTACCEPTING) until ProcessOutput has taken the
/// converted frames; one output holds every frame converted so far up to
/// the buffer's size (INCOMPLETE when frames remain); a rate conversion
/// withholds its filter's lookahead until more input or a drain, and a
/// drain ends with floor(input frames * out rate / in rate) frames since the
/// start or flush. Times run from the last input time, durations are the
/// output's frames rounded to 100 ns; every output is a CleanPoint and the
/// first output after a discontinuous input carries
/// MFSampleExtension_Discontinuity.
///
/// Deviation: the frames a rate conversion withholds are AudioToolbox's
/// lookahead, not Windows' polyphase filter's, so each output of a rate
/// conversion may hold a few frames more or fewer than the recorded one and
/// its time differs by less than one output frame; same-rate conversions
/// match the rows exactly.
///
/// Threading: m_mu guards the state; guest calls are made with it released.

#pragma once

#include <vitreo/common.hpp>
#include "media/contracts/pcm_converter.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mft/mft_dmo_face.hpp"
#include "winapi/media/mft/mft_transform_object.hpp"

#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mft {

class MftResamplerCore;

class MfResamplerMft final : public MfTransformObject, private MftDmoHost {
public:
    static constexpr MfKind kKind = MfKind::Resampler;
    explicit MfResamplerMft(MfPlatManager& mgr);
    ~MfResamplerMft() override;
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfTransformObject::is_kind(k); }

    /// A new resampler answering @p iid at @p out (the M2 HostFactory shape).
    [[nodiscard]] static u32 create(MfPlatManager& mgr, Marshaler& m, const MfGuid& iid, GuestAddr out);

    /// The PCM format of an MF audio type, or MF_E_INVALIDMEDIATYPE.
    [[nodiscard]] static u32 parse_type(const mfconv::Items& t, vitreo::media::PcmFormat& out);
    /// The half filter length (filter quality) the conversion uses.
    [[nodiscard]] int quality() const;

protected:
    [[nodiscard]] const std::vector<MfIface>& companions() const override;
    [[nodiscard]] u64 call_companion(MfIface iface, u32 slot, Marshaler& m) override;
    [[nodiscard]] u32 get_input_stream_info(Marshaler& m, MftInputStreamInfo& out) override;
    [[nodiscard]] u32 get_output_stream_info(Marshaler& m, MftOutputStreamInfo& out) override;
    [[nodiscard]] u32 get_attributes(Marshaler& m, GuestAddr out) override;
    [[nodiscard]] u32 get_output_stream_attributes(Marshaler& m, GuestAddr out) override;
    [[nodiscard]] u32 get_available_type(Marshaler& m, bool input, u32 index, GuestAddr out) override;
    [[nodiscard]] u32 set_type(Marshaler& m, bool input, GuestAddr type, u32 flags) override;
    /// A current type as the DSP's wave format returns it (see the .cpp).
    [[nodiscard]] static mfconv::Items wave_format_keys(mfconv::Items t);
    [[nodiscard]] u32 get_current_type(Marshaler& m, bool input, GuestAddr out) override;
    [[nodiscard]] u32 get_input_status(Marshaler& m, GuestAddr flags) override;
    [[nodiscard]] u32 get_output_status(Marshaler& m, GuestAddr flags) override;
    [[nodiscard]] u32 set_output_bounds(i64 lower, i64 upper) override;
    [[nodiscard]] u32 process_event(Marshaler& m, GuestAddr event) override;
    [[nodiscard]] u32 process_message(Marshaler& m, u32 message, u64 param) override;
    [[nodiscard]] u32 process_input(Marshaler& m, GuestAddr sample, u32 flags) override;
    [[nodiscard]] u32 process_output(Marshaler& m, u32 flags, MftOutputBuffer& buffer, GuestAddr status) override;

private:
    // ---- the type state both faces share (m_mu held) ------------------------------
    [[nodiscard]] static std::vector<mfconv::Items> input_list();
    [[nodiscard]] static std::vector<mfconv::Items> output_list();
    void set_input_locked(std::optional<mfconv::Items> items, bool clear_output);
    void set_output_locked(std::optional<mfconv::Items> items);
    void configure_locked();
    [[nodiscard]] bool configured_locked() const { return m_in && m_out; }
    [[nodiscard]] u32 publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out);

    // ---- IMediaObject (MftDmoFace over this host) / IPropertyStore / IWMResamplerProps
    u32 dmo_types(bool input, std::vector<mfconv::AmMediaType>& out) override;
    u32 dmo_current(bool input, mfconv::AmMediaType& out) override;
    u32 dmo_set_type(Marshaler& m, bool input, const mfconv::AmMediaType& am, bool test_only) override;
    void dmo_clear_type(bool input) override;
    u32 dmo_size_info(bool input, u32& size, u32& lookahead, u32& alignment) override;
    bool dmo_configured() override;
    bool dmo_accepting() override;
    u32 dmo_input(Marshaler& m, std::vector<u8> bytes, u32 flags, i64 time, i64 length) override;
    u32 dmo_output(Marshaler& m, u32 room, Output& out) override;
    void dmo_output_undo() override;
    bool dmo_output_due() override;
    void dmo_flush() override;
    void dmo_discontinuity() override;
    [[nodiscard]] u64 call_property_store(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_resampler_props(u32 slot, Marshaler& m);
    [[nodiscard]] static mfconv::AmMediaType am_of(const mfconv::Items& t);
    void log_unimplemented_once(const char* what);

    MfPlatManager& m_mgr;
    mutable std::mutex m_mu;
    std::optional<mfconv::Items> m_in, m_out;
    std::unique_ptr<MftResamplerCore> m_core;
    int m_quality{30};  // MFPKEY_WMRESAMP_FILTERQUALITY ("GetValue -> VT_I4 30")
    int m_filter{30};   // the half filter length in use: the last FILTERQUALITY or SetHalfFilterLength
    std::optional<std::vector<float>> m_matrix;  // SetUserChannelMtx, out x in
    bool m_logged{false};
    MftDmoFace m_dmo;
};

}  // namespace vitreo::winapi::mft
