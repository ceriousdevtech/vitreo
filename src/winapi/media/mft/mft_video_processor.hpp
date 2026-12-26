// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_video_processor.hpp
/// @brief The Video Processor MFT (CLSID_VideoProcessorMFT) in system memory:
/// IMFTransform, IMFVideoProcessorControl / 2 / 3 (one cell, prefix
/// sharing), IMFRealTimeClientEx and IMFGetService; colour space and format
/// conversion, scaling with the picture aspect ratio kept (letterbox and
/// pillarbox in the border colour), source / destination rectangles,
/// apertures, rotation, mirror, frame-rate conversion and bob de-interlacing,
/// on media::convert_image.
///
/// Contract sources: Learn "Video Processor MFT", IMFVideoProcessorControl
/// (SetBorderColor, SetSourceRectangle, SetDestinationRectangle, SetMirror,
/// SetRotation, SetConstrictionSize), IMFVideoProcessorControl2
/// (SetRotationOverride, EnableHardwareEffects, GetSupportedHardwareEffects),
/// IMFVideoProcessorControl3 (GetNaturalOutputType, EnableSphericalVideo-
/// Processing, SetSphericalVideoProperties, SetOutputDevice),
/// MF_XVP_DISABLE_FRC, MF_MT_VIDEO_ROTATION, MF_MT_MINIMUM_DISPLAY_APERTURE,
/// MF_MT_PIXEL_ASPECT_RATIO; SDK 10.0.26100 mfidl.h / mftransform.h / mfapi.h;
/// and every value Learn leaves open from tests/oracle_data/
/// mf_m5_converter_probe{64,32}.expected "== VP identity / types /
/// conversions / controls / streaming / frame rate" (cited in the .cpp).
/// The type lists and the accept matrix are the recorded ones
/// (mft_video_processor_caps.inc, generated from the recording).
///
/// Timing (rows "VP 30->60 / 30->15 / 30->24 / 30->23.976 / interlaced"):
/// outputs sit on the output frame-rate grid from the first input's time,
/// slot k at round(k * T) with duration floor(T), T = 10^7 * den / num; an
/// input [t, t + d) produces every slot whose centre is at most t + d and
/// shows itself in it. MF_XVP_DISABLE_FRC = 1 passes input times through.
/// pdwStatus is 1 on frame-rate-converted progressive outputs, else 0.
///
/// Deviations: the scaling filter is Lanczos-3 (Windows' is not documented);
/// SetConstrictionSize is kept but does not degrade the picture (the recorded
/// rows show no visible effect); GetNaturalOutputType(NULL) faults on Windows,
/// Vitreo returns E_POINTER; the >8-bit input path (P010 recorded:
/// BEGIN_STREAMING S_FALSE, pdwStatus 0, no sample attributes) is applied to
/// every input deeper than 8 bits, by analogy; rotation by
/// MF_MT_VIDEO_ROTATION is clockwise (the rows do not tell the direction).
///
/// D3D11 mode (Learn-only until mf_m4_d3d_video_probe: the
/// recorded adapter refuses it, "VP D3D SET_D3D_MANAGER -> 80004002", which
/// stays the answer for a manager whose device is not Vitreo's):
/// MFT_MESSAGE_SET_D3D_MANAGER with a manager whose GetVideoService
/// (ID3D11Device) is a Vitreo device enters it (Learn "Direct3D-Aware MFTs",
/// "Video Processor MFT"). While in it and the output subtype is a D3D11
/// video format (NV12, P010, YUY2, AYUV, RGB32 = B8G8R8X8, ARGB32 = B8G8R8A8,
/// A2R10G10B10 = R10G10B10A2, A16B16G16R16F = R16G16B16A16_FLOAT) the MFT
/// provides its output samples (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES): one
/// IMFDXGIBuffer over a texture of the output type's frame size, Usage
/// MF_SA_D3D11_USAGE (DEFAULT), BindFlags MF_SA_D3D11_BINDFLAGS (default
/// RENDER_TARGET | SHADER_RESOURCE, Learn MF_SA_D3D11_BINDFLAGS for a video
/// processor), with MftD3DOutput's pool and back-pressure. A progressive
/// input whose buffer is an IMFDXGIBuffer over a texture of that device is
/// converted on the GPU (MfD3D11Bridge::convert_video, bilinear scaling);
/// other inputs (system memory, interlaced, a texture the GPU pass refuses)
/// are converted on the CPU and uploaded with write_subresource.
///
/// Threading: m_mu guards the state; guest calls are made with it released.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mft/mft_transform_object.hpp"
#include "winapi/media/mft/mft_video_frame.hpp"
#include "winapi/media/mft/mft_d3d_output.hpp"

#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mft {

class MfVideoProcessorMft final : public MfTransformObject {
public:
    static constexpr MfKind kKind = MfKind::VideoProcessor;
    explicit MfVideoProcessorMft(MfPlatManager& mgr);
    ~MfVideoProcessorMft() override;
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfTransformObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    void on_final_release(Marshaler& m) override;

    [[nodiscard]] static u32 create(MfPlatManager& mgr, Marshaler& m, const MfGuid& iid, GuestAddr out);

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
    struct Held {
        std::vector<u8> bytes;
        i64 time{0}, duration{0};
        bool has_time{false};
        bool interlaced{false}, bottom_first{false};
        std::vector<u64> slots;  ///< output slots still owed (FRC), in order
        bool passthrough{false}; ///< MF_XVP_DISABLE_FRC: one output at the input's time
        bool done{false};
        /// D3D11 mode: the input is texture @p src_texture subresource
        /// @p src_sub of @p gpu_sample's IMFDXGIBuffer (one reference on the
        /// sample, released with the input); bytes stay empty.
        GuestAddr gpu_sample{0};
        GuestAddr src_texture{0};
        u32 src_sub{0};
    };

    void ensure_attributes(Marshaler& m);
    [[nodiscard]] u32 check_type_locked(bool input, const mfconv::Items& t, MftVideoType& vt) const;
    [[nodiscard]] bool pair_ok_locked(const MftVideoType& in, const MftVideoType& out) const;
    [[nodiscard]] u32 publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out);
    [[nodiscard]] bool frc_disabled_locked() const;
    [[nodiscard]] bool deep_input_locked() const;
    [[nodiscard]] u64 period_num_locked() const;  ///< T = num / den in 100 ns
    [[nodiscard]] u64 period_den_locked() const;
    [[nodiscard]] u32 render_locked(const Held& h, u64 slot, std::vector<u8>& picture) const;
    [[nodiscard]] u64 call_control(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_control_inner(u32 slot, Marshaler& m);
    [[nodiscard]] u32 natural_output_type(Marshaler& m, GuestAddr out);
    /// The geometry and colour of one output (no bob, no palettes).
    void convert_params_locked(vitreo::media::ConvertParams& p) const;
    /// Converts @p src_bytes laid out as @p in_vt into @p picture laid out as @p out_vt.
    [[nodiscard]] u32 render_view_locked(const Held& h, u64 slot, std::vector<u8> src_bytes, const MftVideoType& in_vt,
                                         const MftVideoType& out_vt, std::vector<u8>& picture) const;
    /// D3D11 mode with a texture output type.
    [[nodiscard]] bool d3d_textures_locked() const;
    [[nodiscard]] MfTextureDesc d3d_desc_locked() const;
    [[nodiscard]] u32 process_output_d3d(Marshaler& m, MftOutputBuffer& b, GuestAddr status);
    [[nodiscard]] u32 set_d3d_manager(Marshaler& m, GuestAddr manager);
    /// The input's texture when @p sample's first buffer is an IMFDXGIBuffer
    /// over a texture the D3D11 owner knows (no reference kept).
    [[nodiscard]] bool input_texture(Marshaler& m, GuestAddr sample, GuestAddr& texture, u32& sub);
    /// Takes m_held (its sample reference is released by the caller with no lock held).
    [[nodiscard]] GuestAddr drop_held_locked();
    /// A held texture input read back into its bytes (contiguous layout) for
    /// the system-memory path, once.
    [[nodiscard]] u32 read_back_held(Marshaler& m);

public:
    /// Test hook: the D3D11-mode output state.
    [[nodiscard]] const MftD3DOutput& d3d_output() const { return *m_d3d; }

private:

    MfPlatManager& m_mgr;
    mutable std::mutex m_mu;
    std::optional<mfconv::Items> m_in, m_out;
    MftVideoType m_in_vt, m_out_vt;
    std::optional<Held> m_held;
    // Frame-rate grid: origin and the next slot.
    bool m_grid{false};
    i64 m_origin{0};
    u64 m_next_slot{0};
    i64 m_last_end{0};
    // IMFVideoProcessorControl* state.
    u32 m_border{0xFF000000u};  ///< A << 24 | R << 16 | G << 8 | B
    std::optional<vitreo::media::PixelRect> m_src_rect, m_dst_rect;
    u32 m_mirror{0}, m_rotation_mode{1}, m_rotation_override{0};
    std::optional<std::pair<i32, i32>> m_constriction;
    // Attribute stores.
    std::shared_ptr<MfAttributeObject> m_attrs, m_out_attrs;
    GuestAddr m_attrs_cell{0};
    std::shared_ptr<MftD3DOutput> m_d3d;
};

}  // namespace vitreo::winapi::mft
