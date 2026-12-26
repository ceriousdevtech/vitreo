// SPDX-License-Identifier: LGPL-2.1-only

/// @file evr_mixer_transform.hpp
/// @brief The IMFTransform face of evr.dll's default mixer: one reference
/// input stream and up to 15 substreams in, one output stream out, Direct3D 9
/// surface samples on both sides, pixels read and written through
/// IDirect3DSurface9::LockRect / UnlockRect vtable calls. The controls
/// (IMFVideoMixerControl2, IMFVideoProcessor, IMFVideoMixerBitmap) stay on
/// EvrMixerObject (evr_media_sink.cpp), which owns one of these and supplies
/// the substream z-order / rectangles and the alpha bitmap through the
/// compose hook.
///
/// Contract sources: Learn "How to Write an EVR Mixer" / "EVR Media Type
/// Negotiation" (the mixer's input types come from the upstream decoder,
/// its output types from the presenter's GetOutputAvailableType loop; the
/// reference stream is stream 0 and cannot be deleted; substreams need the
/// reference stream's type), "Supporting Direct3D 9 surfaces: the mixer
/// reaches the surface with MFGetService(MR_BUFFER_SERVICE)",
/// MFT_MESSAGE_SET_D3D_MANAGER, IMFTransform (each method), mftransform.h,
/// d3d9.h (IDirect3DSurface9 slots GetDesc 12, LockRect 13, UnlockRect 14;
/// D3DSURFACE_DESC, D3DLOCKED_RECT); and the rows of
/// mf_m6_session_probe{64,32}.expected == EVR plugins (winoracle-gpu):
///  - streams in 1..16 out 1..1; GetStreamCount 1 / 1; AddInputStreams(1)
///    then DeleteInputStream(1) S_OK; DeleteInputStream(0)
///    MF_E_INVALIDSTREAMNUMBER;
///  - GetInputAvailableType E_NOTIMPL; GetOutputAvailableType before an
///    input type MF_E_TRANSFORM_TYPE_NOT_SET;
///  - SetInputType before MFT_MESSAGE_SET_D3D_MANAGER (any flags)
///    MF_E_NOT_INITIALIZED; SET_D3D_MANAGER(0) S_OK;
///  - NOTIFY_BEGIN_STREAMING untyped MF_E_TRANSFORM_TYPE_NOT_SET;
///  - a type needs MF_MT_ALL_SAMPLES_INDEPENDENT ("type steps": the base
///    NV12 type MF_E_INVALIDMEDIATYPE, every one with it S_OK);
///  - output types after NV12 176x144 in: RGB32 (176x144), NV12, YUY2,
///    the base GUID with Data1 35 (D3DFMT_A2R10G10B10), then
///    MF_E_NO_MORE_TYPES;
///  - ProcessInput of a sample whose buffer is system memory: a 1D buffer
///    E_NOINTERFACE (no IMFGetService), a 2D buffer E_NOTIMPL; a D3D9
///    surface sample S_OK; then ProcessOutput S_OK once and
///    MF_E_TRANSFORM_NEED_MORE_INPUT after.
/// VIDEO_ZOOM_RECT (Learn "VIDEO_ZOOM_RECT attribute": the source
/// rectangle the presenter sets on the mixer's attribute store; the mixer
/// shows only that part of the picture): the mixed picture is cropped to
/// it before it is scaled to the output type's size; a rectangle outside
/// 0..1 or empty is the whole picture.
/// Choices the rows do not fix (no probe row yet): the stream info flags
/// below, the output picture scaled nearest-neighbour to the output
/// type's size, YUV output with the input's colour description.
///
/// Threading: one mutex for the state; guest calls (surface locks, sample
/// reads) are made without it.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"
#include "winapi/media/mft/mft_video_frame.hpp"

#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline evr {

/// A picture as B, G, R, A bytes, top-down.
struct EvrMixPicture {
    std::vector<u8> px;
    i32 w{0}, h{0};
    /// The reference picture is a woven interlaced frame (its sample's
    /// fields, mft_sample_fields), the bottom field first.
    bool interlaced{false}, bottom_first{false};
    [[nodiscard]] bool valid() const {
        return w > 0 && h > 0 && px.size() >= static_cast<usize>(w) * static_cast<usize>(h) * 4;
    }
};

class EvrMixerTransform {
public:
    struct Hooks {
        /// A substream id was added / deleted (the control state follows).
        std::function<void(u32 id, bool added)> stream;
        /// Draws the substreams (latest picture of each typed substream, by
        /// id) and the alpha bitmap over the reference picture.
        std::function<void(EvrMixPicture& ref, const std::map<u32, EvrMixPicture>& subs)> compose;
        /// IMFTransform::GetAttributes: writes the mixer's attribute store
        /// (one reference) to @p out.
        std::function<u32(Marshaler& m, GuestAddr out)> attributes;
        /// The VIDEO_ZOOM_RECT attribute of the mixer's store (Learn: an
        /// MFVideoNormalizedRect blob, the presenter's source rectangle;
        /// {0, 0, 1, 1} when unset): writes left, top, right, bottom and
        /// returns true when it is set.
        std::function<bool(float (&r)[4])> zoom;
    };

    EvrMixerTransform(MfPlatManager& mgr, Hooks hooks);
    ~EvrMixerTransform() = default;
    EvrMixerTransform(const EvrMixerTransform&) = delete;
    EvrMixerTransform& operator=(const EvrMixerTransform&) = delete;

    /// IMFTransform slots 3..25.
    [[nodiscard]] u64 call(u32 slot, Marshaler& m);
    /// Drops every guest reference (the device manager, pending samples).
    void release_all(Marshaler& m);

    /// The stream ids, 0 first.
    [[nodiscard]] std::vector<u32> stream_ids() const;
    /// The IDirect3DDeviceManager9 set by MFT_MESSAGE_SET_D3D_MANAGER (no
    /// reference), 0 when none.
    [[nodiscard]] GuestAddr device_manager() const;
    /// The reference stream's display size (0x0 untyped) and its pixel
    /// aspect ratio.
    void reference_size(i32& w, i32& h, u32& par_n, u32& par_d) const;
    [[nodiscard]] bool reference_typed() const;
    /// True once an output type is set (SetOutputType, not test-only).
    [[nodiscard]] bool output_typed() const;

private:
    struct Stream {
        std::optional<mfconv::Items> type;
        MftVideoType vt;
        vitreo::media::PixelRect area;      ///< the shown part of the frame
        GuestAddr pending{0};       ///< a sample waiting for ProcessOutput (one reference)
        std::optional<i64> time, duration;
        MftSampleFields fields;     ///< the pending sample's field structure
        EvrMixPicture last;         ///< substreams: the latest picture
        GuestAddr attrs_cell{0};    ///< GetInputStreamAttributes' store (one reference)
    };

    [[nodiscard]] u64 stream_shape(u32 slot, Marshaler& m);
    [[nodiscard]] u32 set_input_type(Marshaler& m, u32 id, GuestAddr type, u32 flags);
    [[nodiscard]] u32 set_output_type(Marshaler& m, GuestAddr type, u32 flags);
    [[nodiscard]] u32 output_types_locked(std::vector<mfconv::Items>& out) const;
    [[nodiscard]] u32 publish_type(Marshaler& m, const mfconv::Items& items, GuestAddr out);
    [[nodiscard]] u32 process_message(Marshaler& m, u32 msg, u64 param);
    [[nodiscard]] u32 process_input(Marshaler& m, u32 id, GuestAddr sample, u32 flags);
    [[nodiscard]] u32 process_output(Marshaler& m, u32 flags, u32 count, GuestAddr buffers, GuestAddr status);
    /// The surface of the sample's first buffer (one reference) or the
    /// recorded refusal.
    [[nodiscard]] u32 sample_surface(Marshaler& m, GuestAddr sample, GuestAddr& surface);
    /// Reads @p surface (type @p vt, shown @p area) into B, G, R, A.
    [[nodiscard]] u32 read_surface(Marshaler& m, GuestAddr surface, const MftVideoType& vt,
                                   const vitreo::media::PixelRect& area, EvrMixPicture& out);
    /// Writes @p pic into @p surface in the output format.
    [[nodiscard]] u32 write_surface(Marshaler& m, GuestAddr surface, const EvrMixPicture& pic);
    void flush_locked(std::vector<GuestAddr>& drop);
    /// @p pic cropped to VIDEO_ZOOM_RECT.
    [[nodiscard]] EvrMixPicture zoomed(EvrMixPicture pic) const;

    MfPlatManager& m_mgr;
    MfRuntime& m_rt;
    Hooks m_hooks;
    mutable std::mutex m_mu;
    std::map<u32, Stream> m_streams;  ///< 0 always present
    std::optional<mfconv::Items> m_out;
    MftVideoType m_out_vt;
    u32 m_out_d3dfmt{0};
    GuestAddr m_manager{0};  ///< IDirect3DDeviceManager9, one reference
    bool m_streaming{false};
};

}  // namespace vitreo::winapi::evr
