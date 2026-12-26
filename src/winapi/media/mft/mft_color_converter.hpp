// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_color_converter.hpp
/// @brief The Color Converter DSP (CLSID_CColorConvertDMO): one object
/// answering IMFTransform, IMediaObject, IPropertyStore, IWMColorConvProps,
/// IMFRealTimeClient and IMFGetService over one type state ("CC IMediaObject
/// identity -> 00000000 same", "CC shared state: ... same"), converting
/// uncompressed video between the subtypes of its lists at one frame size
/// on media::convert_image.
///
/// Contract sources: Learn "Color Converter DSP" (input / output subtypes,
/// MFPKEY_COLORCONV_MODE / SRCLEFT / SRCTOP / DSTLEFT / DSTTOP / WIDTH /
/// HEIGHT, IWMColorConvProps::SetMode / SetFullCroppingParam), IMFTransform
/// and IMediaObject method pages; SDK 10.0.26100 wmcodecdsp.h (IWMColorConvProps
/// vtable, MFPKEY_COLORCONV_* = {dc9100be-1228-416c-9948-6f38f479654f} pid
/// 1..7), mftransform.h, mediaobj.h, mferror.h; and every value Learn leaves
/// open from tests/oracle_data/mf_m5_converter_probe{64,32}.expected
/// "== CC identity / types / conversions / streaming / props / DMO" (cited in
/// the .cpp). Notable recorded rules:
///   - the output type may be set before the input; the two frame sizes must
///     match (MF_E_INVALIDMEDIATYPE otherwise); a new input keeps the output;
///   - SetInputType / SetOutputType with MFT_SET_TYPE_TEST_ONLY (and the DMO's
///     DMO_SET_TYPEF_TEST_ONLY) set the type as well ("GetInputCurrentType
///     after TEST_ONLY -> 00000000");
///   - one input is held until the ProcessOutput that converts it; an output
///     is timed as its input, its duration the input's or 0, CleanPoint set;
///   - SetFullCroppingParam / the crop properties are validated and kept but
///     do not change the converted picture ("crop src 16 out -> ... bc=90",
///     the barcode of the uncropped frame), nor does one write the other
///     ("GetValue(MFPKEY_COLORCONV_SRCLEFT) -> VT_I4 -1" after the calls).
///
/// Deviations: the RGB8 palette the output types carry when the caller gives
/// none is Vitreo's (a 6x6x6 colour cube and 40 greys); Windows' palette
/// content is not recorded (no Windows-derived data). IMFRealTimeClient's
/// methods are not recorded for this object: they follow the decoders'
/// recorded rules.
///
/// Threading: m_mu guards the state; guest calls are made with it released.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mft/mft_dmo_face.hpp"
#include "winapi/media/mft/mft_transform_object.hpp"
#include "winapi/media/mft/mft_video_frame.hpp"

#include <array>
#include <mutex>
#include <optional>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mft {

class MfColorConverterMft final : public MfTransformObject, private MftDmoHost {
public:
    static constexpr MfKind kKind = MfKind::ColorConverter;
    explicit MfColorConverterMft(MfPlatManager& mgr);
    ~MfColorConverterMft() override;
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfTransformObject::is_kind(k); }

    [[nodiscard]] static u32 create(MfPlatManager& mgr, Marshaler& m, const MfGuid& iid, GuestAddr out);

    /// Vitreo's RGB8 palette (MFPaletteEntry order: B | G << 8 | R << 16).
    [[nodiscard]] static const vitreo::media::PixelPalette& default_palette();

protected:
    [[nodiscard]] const std::vector<MfIface>& companions() const override;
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
    struct Held {
        std::vector<u8> bytes;
        std::optional<i64> time, duration;
        u32 dmo_flags{0};  ///< DMO_INPUT_DATA_BUFFERF_* (DMO face input)
    };

    // ---- types (m_mu held) ----------------------------------------------------------------
    [[nodiscard]] std::vector<mfconv::Items> input_list_locked() const;
    [[nodiscard]] std::vector<mfconv::Items> output_list_locked() const;
    [[nodiscard]] u32 check_type_locked(bool input, const mfconv::Items& t, MftVideoType& vt) const;
    [[nodiscard]] u32 publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out);
    [[nodiscard]] u32 convert_locked(std::vector<u8>& picture) const;

    // ---- companions -----------------------------------------------------------------------
    [[nodiscard]] u64 call_property_store(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_color_conv_props(u32 slot, Marshaler& m);
    [[nodiscard]] static u64 call_realtime(u32 slot, Marshaler& m);

    // ---- MftDmoHost --------------------------------------------------------------------------
    u32 dmo_types(bool input, std::vector<mfconv::AmMediaType>& out) override;
    u32 dmo_current(bool input, mfconv::AmMediaType& out) override;
    u32 dmo_set_type(Marshaler& m, bool input, const mfconv::AmMediaType& am, bool test_only) override;
    void dmo_clear_type(bool input) override;
    u32 dmo_size_info(bool input, u32& size, u32& lookahead, u32& alignment) override;
    bool dmo_configured() override;
    bool dmo_accepting() override;
    u32 dmo_input(Marshaler& m, std::vector<u8> bytes, u32 flags, i64 time, i64 length) override;
    u32 dmo_output(Marshaler& m, u32 room, Output& out) override;
    bool dmo_output_due() override;
    void dmo_flush() override;
    void dmo_discontinuity() override;

    MfPlatManager& m_mgr;
    MftDmoFace m_dmo;
    mutable std::mutex m_mu;
    std::optional<mfconv::Items> m_in, m_out;
    MftVideoType m_in_vt, m_out_vt;
    std::optional<Held> m_held;
    bool m_drained{false};  ///< COMMAND_DRAIN with an input held: the next input replaces it
    i32 m_mode{0};                         ///< IWMColorConvProps::SetMode
    std::array<i32, 6> m_crop{-1, -1, -1, -1, -1, -1};   ///< SetFullCroppingParam
    std::array<i32, 7> m_props{-1, -1, -1, -1, -1, -1, 0};  ///< MFPKEY_COLORCONV_* pid 1..7
};

}  // namespace vitreo::winapi::mft
