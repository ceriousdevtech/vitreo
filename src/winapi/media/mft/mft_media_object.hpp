// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_media_object.hpp
/// @brief The MP3 decoder's DirectX Media Object face (IMediaObject,
/// mediaobj.h) and its IPropertyStore (propsys.h), on the same object as
/// its IMFTransform and sharing one type state and one streaming core
/// ("MP3 IMediaObject identity -> 00000000 same", "MP3 shared state: ...").
///
/// Contract sources: Learn "IMediaObject interface" and each method page
/// (DMO_E_INVALIDSTREAMINDEX for a bad stream index, DMO_E_NO_MORE_ITEMS
/// past the type list, DMO_E_TYPE_NOT_SET before a type, DMO_SET_TYPEF_
/// TEST_ONLY / _CLEAR, ProcessInput holding its buffer and
/// DMO_E_NOTACCEPTING while it does, ProcessOutput's DMO_OUTPUT_DATA_BUFFER
/// and S_FALSE when nothing is produced, Lock), "IMediaBuffer interface";
/// mediaobj.h (vtable, DMO_OUTPUT_DATA_BUFFER: x64 32 bytes at 0/8/16/24,
/// x86 24 bytes at 0/4/8/16), mediaerr.h (DMO_E_*), mmreg.h / ksmedia.h
/// (WAVEFORMATEXTENSIBLE); Learn "IPropertyStore"; mferror.h
/// MF_E_TRANSFORM_PROPERTY_PID_NOT_RECOGNIZED; and the recorded "== MP3
/// more" rows for every value Learn leaves open (cited in the .cpp).
///
/// Input holding (mf_m3_fix1_probe "MP3 DMO holding and flags"): ProcessInput
/// keeps a reference on the IMediaBuffer until the ProcessOutput that takes
/// its data ("MP3 DMO refs ProcessInput AU 0 -> 00000000 refs=2", "after
/// ProcessOutput: AU 0 refs=1"), Flush or the object's release; a held buffer
/// survives SetInputType CLEAR, a new input type and SetOutputType ("after
/// CLEAR: AU 1 refs=2", "ProcessOutput after the new input type -> 00000001
/// flags=0x1", "after that ProcessOutput: AU 1 refs=1").
///
/// dwFlags: undefined ProcessInput / ProcessOutput bits are accepted and
/// ignored, and rtTimelength never reaches the output ("MP3 DMO flags
/// ProcessInput 0x80000000 ... -> 00000000", "ProcessOutput 0x80000000 ->
/// 00000001", "timelength 1 ProcessOutput after AU 3 -> ... len=402721" as
/// without the flag).
///
/// The IMediaObject argument rules, structure layouts and the held buffer's
/// reference are MftDmoFace's (dmo_holds_input_buffer); this class is its
/// host over the decoder's type state and core.
///
/// Threading: the MFT's m_mu; IMediaBuffer calls (AddRef / Release too) are
/// made with it released.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mft/mft_dmo_face.hpp"

#include <optional>
#include <vector>

namespace vitreo::winapi::inline mft {

class MfAudioDecoderMft;

class MftMediaObjectFace final : private MftDmoHost {
public:
    explicit MftMediaObjectFace(MfAudioDecoderMft& owner);
    /// IMediaObject slots 3..23.
    [[nodiscard]] u64 call_media_object(u32 slot, Marshaler& m) { return m_face.call(slot, m); }
    /// IPropertyStore slots 3..7.
    [[nodiscard]] u64 call_property_store(u32 slot, Marshaler& m);
    void on_final_release(Marshaler& m);

    /// The DMO_MEDIA_TYPE of an output type: subtype MEDIASUBTYPE_PCM,
    /// FORMAT_WaveFormatEx with a 40-byte WAVEFORMATEXTENSIBLE whose
    /// wFormatTag is WAVE_FORMAT_EXTENSIBLE for float and WAVE_FORMAT_PCM for
    /// integer samples ("MP3 DMO GetOutputType 0 -> ... MFAudioFormat_PCM
    /// fmt=WaveFormatEx ... cb=40 tag=0xfffe", "1 -> ... cb=40 tag=0x1").
    [[nodiscard]] static mfconv::AmMediaType output_am(const mfconv::Items& t);

private:
    struct Held {
        std::vector<u8> bytes;
        std::optional<i64> time;
        bool discontinuity{false};
    };
    // ---- MftDmoHost (the owner's m_mu taken in each) ----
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
    bool dmo_holds_input_buffer() const override { return true; }

    MfAudioDecoderMft& m_owner;
    std::optional<Held> m_held;  // guarded by the owner's m_mu
    MftDmoFace m_face;
};

}  // namespace vitreo::winapi::mft
