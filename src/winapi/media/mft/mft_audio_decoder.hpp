// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_audio_decoder.hpp
/// @brief The built-in AAC, MP3 and MPEG-1/2 audio decoder MFTs in
/// system-memory mode: one class, the per-decoder differences in
/// MftAudioProfile, the streaming rules in MftAudioCore. The MP3 decoder
/// also answers IMediaObject and IPropertyStore (mft_media_object.hpp) on the
/// same object and the same type state ("MP3 more ... shared state").
///
/// Contract sources: Learn IMFTransform (every method), "Basic MFT
/// Processing Model", "AAC Decoder" (MF_MT_AAC_PAYLOAD_TYPE 0 / 1 / 3,
/// MF_MT_USER_DATA = the HEAACWAVEINFO tail after WAVEFORMATEX, 12 bytes,
/// then the AudioSpecificConfig; MFAudioFormat_ADTS), "MP3 Audio Decoder",
/// "MPEG Audio Decoder", MFT_MESSAGE_TYPE; mmreg.h (WAVE_FORMAT_RAW_AAC1
/// 0x00FF), ksmedia.h SPEAKER_*; the recordings
/// mf_audio_mft_probe{64,32}.expected and mf_m3_decoder_probe{64,32}.expected
/// for everything Learn leaves open (cited at each rule).
///
/// Input types (rows "<C> SetInputType ..."): AAC accepts payload 0, 1 and 3
/// (2 is MF_E_INVALIDMEDIATYPE), requires MF_MT_USER_DATA of at least the 12
/// HEAACWAVEINFO bytes, takes the AudioSpecificConfig after them (which must
/// parse: "ASC with escape sample-rate index -> c00d36b4") or, header only,
/// builds an AAC-LC config from the rate and channels; RAW_AAC1's user data
/// is the AudioSpecificConfig alone; MFAudioFormat_ADTS needs none. MP3
/// accepts MFAudioFormat_MP3 at any rate; MPEG accepts MFAudioFormat_MPEG at
/// the MPEG-1 / MPEG-2 rates (16, 22.05, 24, 32, 44.1, 48 kHz).
///
/// Deviations: "MP3 args ProcessOutput sample
/// with no buffers" faults on Windows; Vitreo returns E_INVALIDARG. The
/// leading samples AudioToolbox trims beyond Windows' decoder delay are
/// output as silence (option b). A stream AudioToolbox refuses fails
/// ProcessOutput with E_FAIL and one UNIMPLEMENTED line.
///
/// Input holding (MftAudioInputHold): a held input sample carries a
/// reference, released when its data is consumed, on a flush and at the
/// MFT's final release ("<C> refs ..." rows of mf_m3_fix1_probe).
///
/// Threading: m_mu guards the types and the core; guest calls (the input
/// sample read, AddRef / Release of a held sample, the output buffer write,
/// IMediaBuffer calls) are made with it released. A taken output whose
/// buffer cannot be written is put back (MftAudioCore::undo_take).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mft/mft_audio_core.hpp"
#include "winapi/media/mft/mft_audio_profile.hpp"
#include "winapi/media/mft/mft_transform_object.hpp"

#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mft {

class MftMediaObjectFace;

class MfAudioDecoderMft final : public MfTransformObject {
public:
    static constexpr MfKind kKind = MfKind::AudioDecoder;
    MfAudioDecoderMft(MfPlatManager& mgr, const MftAudioProfile& profile);
    ~MfAudioDecoderMft() override;
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfTransformObject::is_kind(k); }
    void on_final_release(Marshaler& m) override;

    /// A new decoder MFT answering @p iid at @p out (the M2 HostFactory shape).
    [[nodiscard]] static u32 create(MfPlatManager& mgr, const MftAudioProfile& profile, Marshaler& m,
                                    const MfGuid& iid, GuestAddr out);

    [[nodiscard]] const MftAudioProfile& profile() const { return m_profile; }

    // ---- the type state both faces share ------------------------------------------
    /// MF_E_INVALIDMEDIATYPE or S_OK, and the stream description.
    [[nodiscard]] u32 validate_input(const mfconv::Items& t, MftAudioStream* stream) const;
    /// GetOutputAvailableType's list for the current input type (empty without one).
    [[nodiscard]] std::vector<mfconv::Items> output_list() const;

protected:
    [[nodiscard]] const std::vector<MfIface>& companions() const override { return m_profile.companions; }
    [[nodiscard]] u64 call_companion(MfIface iface, u32 slot, Marshaler& m) override;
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
    friend class MftMediaObjectFace;

    [[nodiscard]] std::vector<mfconv::Items> output_list_locked() const;
    [[nodiscard]] u32 validate_output_locked(const mfconv::Items& t) const;
    /// Stores @p items as the input / output type (nullopt clears), updating the core.
    void set_input_locked(std::optional<mfconv::Items> items, const MftAudioStream& stream);
    void set_output_locked(std::optional<mfconv::Items> items);
    [[nodiscard]] u32 output_block_locked() const;
    [[nodiscard]] u32 publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out);
    void log_unsupported_locked(const std::string& why);
    void end_of_drain(Marshaler& m, MftOutputBuffer& b, bool drain_ended);
    [[nodiscard]] bool refusing_input_locked() const;
    /// Takes every held input reference out (flush, final release); the
    /// caller releases them with m_mu released.
    [[nodiscard]] std::vector<GuestAddr> drop_held_locked();
    /// IUnknown::AddRef / Release on a guest object, m_mu released.
    void add_ref_guest(Marshaler& m, GuestAddr obj);
    void release_guest(Marshaler& m, GuestAddr obj);
    void release_guest(Marshaler& m, const std::vector<GuestAddr>& objs);

    MfPlatManager& m_mgr;
    const MftAudioProfile& m_profile;

    mutable std::mutex m_mu;
    std::optional<mfconv::Items> m_in, m_out;
    MftAudioCore m_core;
    /// UntilConsumed: the sample ProcessInput took and ProcessOutput has not,
    /// its data and the reference held on it (@c ref).
    struct HeldInput {
        std::vector<u8> bytes;
        std::optional<i64> time;
        bool discontinuity{false};
        GuestAddr ref{0};
    };
    std::optional<HeldInput> m_held;
    /// UntilExhausted: the sample whose data the core is still decoding (a
    /// reference is held on it).
    GuestAddr m_kept{0};
    MfAttributeStore m_store;
    bool m_store_ready{false};
    bool m_unsupported_logged{false};
    std::unique_ptr<MftMediaObjectFace> m_dmo;
};

}  // namespace vitreo::winapi::mft
