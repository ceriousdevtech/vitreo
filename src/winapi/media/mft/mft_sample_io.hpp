// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_sample_io.hpp
/// @brief How a decoder MFT reads ProcessInput's IMFSample and writes
/// ProcessOutput's MFT_OUTPUT_DATA_BUFFER::pSample, for Vitreo's own samples
/// and buffers and for guest-implemented ones alike.
///
/// Contract sources: Learn IMFTransform::ProcessInput / ProcessOutput, "Basic
/// MFT Processing Model" (the input is the sample's whole payload; an output
/// buffer the client supplies is written and its current length set),
/// IMFSample::ConvertToContiguousBuffer / GetSampleTime (MF_E_NO_SAMPLE_
/// TIMESTAMP when unset) / GetSampleDuration, IMFMediaBuffer::Lock /
/// Unlock / GetMaxLength / SetCurrentLength, IMF2DBuffer::Lock2D (scanline 0
/// and a pitch that may be negative for a bottom-up image) / Unlock2D,
/// mfapi.h MFSampleExtension_CleanPoint / _Discontinuity / _DecodeTimestamp.
///
/// Direct3D 9 surface output buffers (Learn "Uncompressed Video Buffers":
/// a DirectX surface buffer's surface is reached with
/// MFGetService(MR_BUFFER_SERVICE, IID_IDirect3DSurface9); recorded == DXVA2
/// manager: the EVR's surface buffer answers GetMaxLength / Lock E_NOTIMPL
/// and no IMF2DBuffer; == EVR software decoder session: a software decoder
/// writes the caller's surface sample): the target writes the surface
/// through IDirect3DSurface9::LockRect / UnlockRect (d3d9.h slots 13 / 14),
/// its pitch and size those of the locked rectangle (max_length() is 0
/// until lock()), and sets no current length.
///
/// Host fast paths: a Vitreo sample whose buffers are Vitreo buffers is read
/// (input), and one whose first buffer is a Vitreo buffer without an
/// IMF2DBuffer face is written (output), through the objects' own methods
/// with no guest vtable call: the same calls, the same results, minus the
/// guest round trips.
///
/// Threading: every function makes guest calls; the caller holds no MF lock.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <memory>
#include <optional>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mft {

struct MftInputSample {
    std::vector<u8> bytes;  // contiguous payload
    std::optional<i64> time, duration;
    bool clean_point{false}, discontinuity{false};
    std::optional<i64> decode_timestamp;  // MFSampleExtension_DecodeTimestamp
    u32 buffer_count{0};
    /// True when the sample was read without any guest vtable call.
    bool host_fast_path{false};
};

/// Reads a sample. Returns S_OK, E_POINTER for a NULL sample, or the
/// failing call's HRESULT (ConvertToContiguousBuffer, Lock, a getter other
/// than the documented "not set" results). With @p payload false the
/// buffers are counted but not read (bytes stays empty).
[[nodiscard]] u32 mft_read_input_sample(MfRuntime& rt, Marshaler& m, GuestAddr sample, MftInputSample& out,
                                        bool payload = true);

/// The pSample of an MFT_OUTPUT_DATA_BUFFER. Holds a reference on its first
/// buffer (and its IMF2DBuffer face) until close().
class MftOutputTarget {
public:
    /// sample 0: present() false. A sample with no buffer: present() true,
    /// has_buffer() false.
    [[nodiscard]] static u32 open(MfRuntime& rt, Marshaler& m, GuestAddr sample, MftOutputTarget& out);
    [[nodiscard]] bool present() const { return m_sample != 0; }
    [[nodiscard]] bool has_buffer() const { return m_buffer != 0; }
    [[nodiscard]] bool is_2d() const { return m_2d != 0; }
    /// The buffer is a Direct3D 9 surface (see above): lock() is LockRect.
    [[nodiscard]] bool is_surface() const { return m_surface != 0; }
    /// The surface's D3DSURFACE_DESC Width / Height, known after lock().
    [[nodiscard]] u32 surface_width() const { return m_surface_w; }
    [[nodiscard]] u32 surface_height() const { return m_surface_h; }
    /// True when the sample is written with no guest vtable call.
    [[nodiscard]] bool host_fast_path() const { return m_host_buffer != nullptr; }
    [[nodiscard]] GuestAddr sample() const { return m_sample; }
    /// The first buffer's IMFMediaBuffer (no extra reference).
    [[nodiscard]] GuestAddr buffer() const { return m_buffer; }
    [[nodiscard]] u32 max_length() const { return m_max; }
    /// IMFSample::GetBufferCount of the sample.
    [[nodiscard]] u32 buffer_count() const { return m_count; }
    /// Lock2D when the buffer answers IMF2DBuffer (pitch as reported, may be
    /// negative), else Lock (pitch 0: the caller uses the type's stride).
    [[nodiscard]] u32 lock(Marshaler& m, GuestAddr& data, i32& pitch);
    /// SetCurrentLength(written) then Unlock2D / Unlock.
    [[nodiscard]] u32 unlock(Marshaler& m, u32 written_length);
    [[nodiscard]] u32 set_time(Marshaler& m, std::optional<i64> t, std::optional<i64> d);
    [[nodiscard]] u32 set_u32_attribute(Marshaler& m, const MfGuid& key, u32 v);
    [[nodiscard]] u32 set_u64_attribute(Marshaler& m, const MfGuid& key, u64 v);
    [[nodiscard]] u32 delete_attribute(Marshaler& m, const MfGuid& key);
    /// Releases the held buffer interfaces.
    void close(Marshaler& m);

private:
    MfRuntime* m_rt{nullptr};
    GuestAddr m_sample{0}, m_buffer{0}, m_2d{0};
    GuestAddr m_surface{0};  // IDirect3DSurface9 of a surface buffer, one reference
    /// The surface's D3DSURFACE_DESC Format / Width / Height (GetDesc at lock).
    [[nodiscard]] u32 lock_surface(Marshaler& m, GuestAddr& data, i32& pitch);
    // The host fast path (both set, or neither): no reference is taken on
    // the buffer, as no guest code runs between open() and close().
    std::shared_ptr<MfSampleObject> m_host_sample;
    std::shared_ptr<MfBufferObject> m_host_buffer;
    u32 m_max{0};
    u32 m_count{0};
    u32 m_surface_w{0}, m_surface_h{0};
};

/// Slot of a method in a generated vtable table (mf_vtable_table.inc).
[[nodiscard]] u32 mft_slot(MfIface iface, const char* method);

/// The field structure of one video sample (Learn "Video Interlacing",
/// MFSampleExtension_Interlaced / _BottomFieldFirst): a sample attribute
/// that is set wins over the type's MF_MT_INTERLACE_MODE (@p type_interlaced
/// for FieldInterleaved* / MixedInterlaceOrProgressive, bottom first for
/// FieldInterleavedLowerFirst, @p type_mode). A guest sample is read through
/// IMFAttributes::GetUINT32 (no MF lock may be held).
struct MftSampleFields {
    bool interlaced{false}, bottom_first{false};
};
[[nodiscard]] MftSampleFields mft_sample_fields(MfRuntime& rt, Marshaler& m, GuestAddr sample, bool type_interlaced,
                                                u32 type_mode);

}  // namespace vitreo::winapi::mft
