// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_video_decoder.hpp
/// @brief The built-in H.264 and HEVC decoder MFTs in system-memory mode:
/// one class, the per-codec differences in MftVideoProfile.
///
/// Contract sources: Learn IMFTransform (every method), "Basic MFT
/// Processing Model", "Handling Stream Changes", "H.264 Video Decoder",
/// "H.265 / HEVC Video Decoder", MFT_MESSAGE_TYPE, MF_LOW_LATENCY,
/// "Video Media Types" / MFVideoArea (apertures), mfobjects.h colour enums
/// against Rec. ITU-T H.273 Tables 2-4; the recordings
/// mf_video_mft_probe{64,32}.expected and mf_m3_decoder_probe{64,32}.expected
/// for everything Learn leaves open (cited at each rule in the .cpp and in
/// mft_video_profile.cpp).
///
/// Stream-change rule (rows "== Stream change details", "== Change on
/// equal size"): the pictures of one format are delivered, then the first
/// ProcessOutput whose next picture has another format returns
/// MF_E_TRANSFORM_STREAM_CHANGE with MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE
/// in dwStatus, the current output type kept ("current -> 00000000"), and
/// keeps returning it until the client sets an output type from the new
/// list. The new list is built at the coded size with the cropping as the
/// three apertures, MF_MT_VIDEO_NOMINAL_RANGE and the VUI colour when coded.
/// HEVC reports a change for every first picture; H.264 only when the
/// coded size or the display area differs from the current type.
///
/// Drain (rows "<C> drain flush"): H.264 takes input after COMMAND_DRAIN
/// and drains it with the rest (the drain starts at the next
/// ProcessOutput); HEVC refuses input until the drain ends. Both need a
/// random-access point after a drain and after a flush.
///
/// Deviations from Windows: the faulting HEVC
/// GetInputStreamInfo / GetOutputStreamInfo before configuration and
/// NOTIFY_BEGIN_STREAMING before configuration return
/// MF_E_TRANSFORM_TYPE_NOT_SET / S_OK; VideoToolbox returns the cropped
/// picture, so the padding columns / rows of the coded-size output are the
/// edge samples replicated (Windows has the decoder's own padding there);
/// pictures VT cannot decode at all fail ProcessInput with E_FAIL.
///
/// Threading: m_mu guards the MFT state; m_decode_mu serialises
/// IVideoDecoder::decode / drain / flush (its picture queue is its own and
/// thread-safe). Guest calls (the input sample read, the output buffer
/// write) are made with neither held: a picture taken for delivery is
/// pushed back to the head of the queue when the write leaves it with the
/// decoder (NULL sample, refused flags), and dropped where Windows drops it
/// (a buffer that is too small or fails to lock, rows "== Output buffers").

#pragma once

#include <vitreo/common.hpp>
#include "media/codec/h264_decode_model.hpp"
#include "media/contracts/video_decoder.hpp"
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mft/mft_codec_api.hpp"
#include "winapi/media/mft/mft_d3d_output.hpp"
#include "winapi/media/mft/mft_transform_object.hpp"
#include "winapi/media/mft/mft_video_profile.hpp"

#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mft {

class MfVideoDecoderMft final : public MfTransformObject {
public:
    static constexpr MfKind kKind = MfKind::VideoDecoder;
    MfVideoDecoderMft(MfPlatManager& mgr, const MftVideoProfile& profile, std::unique_ptr<vitreo::media::IVideoDecoder> dec);
    ~MfVideoDecoderMft() override;
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfTransformObject::is_kind(k); }
    void on_final_release(Marshaler& m) override;

    /// A new decoder MFT answering @p iid at @p out (the M2 HostFactory shape).
    [[nodiscard]] static u32 create(MfPlatManager& mgr, const MftVideoProfile& profile, Marshaler& m, const MfGuid& iid,
                                    GuestAddr out);

    /// Test hooks: CPU plane copies made by deliver() (process-wide; D3D
    /// zero-copy outputs make none), and this decoder's D3D11 output.
    [[nodiscard]] static u64 cpu_plane_copies();
    [[nodiscard]] const MftD3DOutput& d3d_output() const { return *m_d3d; }

protected:
    [[nodiscard]] const std::vector<MfIface>& companions() const override { return m_profile.companions; }
    [[nodiscard]] u64 call_companion(MfIface iface, u32 slot, Marshaler& m) override;
    [[nodiscard]] u64 rate_support_call(u32 slot, Marshaler& m);
    [[nodiscard]] u64 rate_control_call(u32 slot, Marshaler& m);
    /// IsRateSupported's range check (shared by IMFRateControl::SetRate).
    [[nodiscard]] static u32 check_rate(bool thin, float rate, float& nearest);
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
    struct Geometry {
        u32 width{0}, height{0};  // MF_MT_FRAME_SIZE
        bool has_size{false};
        std::optional<vitreo::media::PictureFormat> format;  // after a stream change
    };
    struct InputFacts {
        bool discontinuity{false};
    };
    [[nodiscard]] Geometry geometry_locked() const;
    [[nodiscard]] const std::vector<MfGuid>& output_list_locked() const;
    [[nodiscard]] mfconv::Items output_type_locked(const MfGuid& subtype) const;
    [[nodiscard]] u32 publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out);
    [[nodiscard]] bool needs_change_locked(const vitreo::media::PictureFormat& f);
    [[nodiscard]] u32 validate_input(const mfconv::Items& t) const;
    [[nodiscard]] u32 validate_output_locked(const mfconv::Items& t) const;
    void ensure_attributes(Marshaler& m);
    [[nodiscard]] std::optional<i64> frame_duration_locked() const;
    /// Writes @p pic into the output sample; returns the HRESULT and whether
    /// the picture was consumed.
    [[nodiscard]] u32 deliver(Marshaler& m, const vitreo::media::DecodedPicture& pic, GuestAddr sample, bool& consumed);
    /// Sample time, duration and discontinuity of @p pic (consumes its input facts).
    void output_timing_locked(const vitreo::media::DecodedPicture& pic, std::optional<i64>& time, std::optional<i64>& duration,
                              bool& disc);
    /// D3D mode: a manager is set and the output type is negotiated.
    [[nodiscard]] bool d3d_mode_locked() const;
    /// D3D mode and the current output subtype is a texture subtype.
    [[nodiscard]] bool d3d_textures_locked() const;
    /// D3D mode in a state where Windows' decoder hands out nothing (H.264
    /// with a non-texture subtype, HEVC with MF_SA_D3D11_SHARED): decoded
    /// pictures are dropped and every pull is NEED_MORE_INPUT.
    [[nodiscard]] bool d3d_outputs_nothing_locked() const;
    /// GetOutputAvailableType's list (D3D mode narrows HEVC's to textures).
    [[nodiscard]] std::vector<MfGuid> offered_outputs_locked() const;
    /// A UINT32 allocator attribute of the output stream store (the MFT-level
    /// store is ignored: "[mft BINDFLAGS=DECODER|SHADER_RESOURCE] ... bind=D3D11_BIND_DECODER").
    [[nodiscard]] std::optional<u32> d3d_stream_attr_locked(const MfGuid& key) const;
    /// The output texture's description (mf_m4_d3d_video_probe "[stream ...]").
    [[nodiscard]] MfTextureDesc d3d_desc_locked(const vitreo::media::DecodedPicture& pic) const;
    /// Provided samples out before ProcessOutput waits (profile d3d_max_held;
    /// MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT does not change it).
    [[nodiscard]] u32 d3d_cap_locked() const;
    [[nodiscard]] u32 process_output_d3d(Marshaler& m, MftOutputBuffer& b, GuestAddr status);
    /// H.264 in D3D11 mode with texture outputs: the decode model decides
    /// when a picture is decoded and output and when ProcessOutput waits
    /// (media::codec::H264DecodeModel).
    [[nodiscard]] bool uses_model_locked() const;
    /// D7: records a replaced device (checked while in D3D mode); true once
    /// the decoder has lost its device.
    [[nodiscard]] bool check_device_lost(Marshaler& m);
    /// D7: a lost decoder's ProcessOutput: a due stream change is still
    /// reported, every decoded picture is dropped, and the answer is
    /// MF_E_TRANSFORM_NEED_MORE_INPUT where Windows blocks (decision 2).
    [[nodiscard]] u32 process_output_lost(Marshaler& m, MftOutputBuffer& b, GuestAddr status);
    /// The model's wait-and-decode loop of one ProcessOutput; false when a
    /// wait was cut by SET_D3D_MANAGER(0) (the caller answers E_INVALIDARG).
    [[nodiscard]] bool model_decode_until_output();

    MfPlatManager& m_mgr;
    const MftVideoProfile& m_profile;

    mutable std::mutex m_mu;
    std::optional<mfconv::Items> m_in, m_out;    // current types
    std::optional<vitreo::media::PictureFormat> m_out_format;  // format the output type was negotiated for
    std::optional<vitreo::media::PictureFormat> m_change_format;  // pending STREAM_CHANGE
    bool m_change_pending{false};
    /// The D3D manager's device was replaced mid-stream. Sticky for the
    /// decoder's life (winoracle-gpu: nothing comes out after
    /// ResetDevice(dev2), SET_D3D_MANAGER again, or SET_D3D_MANAGER(0)).
    bool m_device_lost{false};
    /// The D3D11 output array's slice count of the last picture (H.264,
    /// MaxDpbFrames + 7), 0 before one: the provided-sample cap never
    /// exceeds it (an outstanding sample holds its slice).
    u32 m_d3d_slices{0};
    /// H.264 D3D11 mode. The model is fed the access units the host decoder
    /// accepted while D3D mode is on; m_model_slices is the array size, set
    /// when the array is made for a MaxDpbFrames (m_model_dpb_frames) from
    /// MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT then.
    vitreo::media::codec::H264DecodeModel m_model;
    u32 m_model_slices{0};
    u32 m_model_dpb_frames{0};
    bool m_drain_requested{false}, m_draining{false};
    u64 m_next_index{0};
    std::unordered_map<u64, InputFacts> m_inputs;
    i64 m_last_time{0};
    GuestAddr m_d3d_manager{0};
    std::shared_ptr<class MfAttributeObject> m_attrs;
    GuestAddr m_attrs_cell{0};
    std::unique_ptr<MftCodecApi> m_codec_api;
    std::shared_ptr<MfAttributeObject> m_out_attrs;  // GetOutputStreamAttributes(0): one store
    std::shared_ptr<MftD3DOutput> m_d3d;
    bool m_unsupported_logged{false};

    std::mutex m_decode_mu;
    // IMFRateControl state ("H264 rate control GetRate -> 00000000 thin=0
    // rate=1.000" on a fresh decoder); guarded by m_rate_mu.
    std::mutex m_rate_mu;
    bool m_rate_thin{false};
    float m_rate{1.0f};
    std::unique_ptr<vitreo::media::IVideoDecoder> m_dec;
};

/// H.273 code points (colour_primaries, transfer_characteristics,
/// matrix_coefficients) to the mfobjects.h enums; nullopt when MF has no
/// value for the code point (the attribute is then left absent).
[[nodiscard]] std::optional<u32> mft_mf_primaries(u8 h273);
[[nodiscard]] std::optional<u32> mft_mf_transfer(u8 h273);
[[nodiscard]] std::optional<u32> mft_mf_matrix(u8 h273);

}  // namespace vitreo::winapi::mft
