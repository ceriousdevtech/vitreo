// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_object_buffers.hpp
/// @brief mfplat.dll's media buffers over an object the guest owns:
/// MFCreateDXSurfaceBuffer (an IDirect3DSurface9) and MFCreateWICBitmapBuffer
/// (an IWICBitmap). Each is IMFMediaBuffer + IMF2DBuffer2 + IMFGetService
/// over the object's own lock (IDirect3DSurface9::LockRect / UnlockRect,
/// IWICBitmap::Lock / the IWICBitmapLock's Release), called through the
/// guest vtable. Reached from the M7 inventory table only.
///
/// Contract sources: Learn MFCreateDXSurfaceBuffer, MFCreateWICBitmapBuffer,
/// IMFMediaBuffer, IMF2DBuffer / IMF2DBuffer2 (each method),
/// IMFGetService::GetService + MR_BUFFER_SERVICE, IDirect3DSurface9::GetDesc
/// / LockRect / UnlockRect, IWICBitmapSource::GetSize / GetPixelFormat,
/// IWICBitmap::Lock, IWICBitmapLock::GetStride / GetDataPointer; SDK
/// d3d9.h / d3d9types.h / wincodec.h (vtable order, D3DLOCKED_RECT,
/// D3DSURFACE_DESC); and winoracle-gpu, both ABIs identical:
/// mf_m7_inventory_b_probe "dxsurface ..." / "wic ..." and
/// mf_m7_inventory_c_probe "c dxsurface ..." / "c wic ...":
///  - DXSurface: riid must be IID_IDirect3DSurface9 (E_INVALIDARG), a NULL
///    surface faults, a non-surface (a texture too) E_NOINTERFACE with
///    *ppBuffer NULL; every surface format D3D9 creates is accepted, the
///    planar ones (NV12, YV12, P010) only top-down (MF_E_INVALIDMEDIATYPE);
///  - WIC: riid is not checked (IUnknown accepted), a NULL bitmap faults, a
///    non-bitmap E_NOINTERFACE; only 8bppGray, 16bppGray, 32bppBGR, 32bppBGRA,
///    32bppPBGRA, 32bppRGB, 32bppRGBA, 64bppRGBA and 64bppRGBAHalf are
///    accepted (every other WIC format E_INVALIDARG);
///  - the buffer holds one reference on the object; max length = contiguous
///    length = the rows packed at DWORD-aligned width (planar planes
///    unpadded: NV12 30x10 450, P8 30x10 320, WIC 8bppGray 30x10 320 also
///    with a 100-byte caller stride); current length 0 until a lock, the
///    maximum after one, SetCurrentLength takes any value;
///  - Lock2D = the object's lock (its pitch, positive also bottom-up),
///    nests; Lock is a contiguous copy (rows flipped when bottom-up) written
///    back at the last Unlock; Lock while Lock2D is held MF_E_INVALIDREQUEST,
///    Lock2D while Lock is held MF_E_UNEXPECTED; an unbalanced Unlock /
///    Unlock2D and GetScanline0AndPitch unlocked
///    HRESULT_FROM_WIN32(ERROR_WAS_UNLOCKED); the object's lock failure is
///    returned as is (D3DERR_INVALIDCALL, WINCODEC_ERR_ALREADYLOCKED);
///  - Lock2DSize accepts any flags, length = pitch * rows of every plane in
///    pitch units, scanline 0 = buffer start; IsContiguousFormat FALSE;
///    ContiguousCopyTo / From E_INVALIDARG below the contiguous length (in the
///    1D Lock's row order); Copy2DTo E_INVALIDARG into a smaller buffer, else
///    a scanline-by-scanline copy; no IMFDXGIBuffer;
///  - GetService(MR_BUFFER_SERVICE) is the object's QueryInterface; the
///    final release does not unlock an object a lock was left on.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_buffers.hpp"

#include <mutex>
#include <vector>

namespace vitreo::winapi::inline mfplat {

class MfObjectBuffer : public MfBufferObject {
public:
    static constexpr MfKind kKind = MfKind::ObjectBuffer;
    /// One plane in units of the lock pitch (bytes = pitch * num / den).
    struct Plane {
        u32 offset_num{0}, offset_den{1};  ///< plane start = pitch * num / den
        u32 pitch_num{1}, pitch_den{1};    ///< plane pitch = pitch * num / den
        u32 row_bytes{0};                  ///< bytes of a row in the contiguous form
        u32 rows{0};
    };
    /// Takes over one reference on @p object.
    MfObjectBuffer(MfRuntime& rt, GuestAddr object, std::vector<Plane> planes, u32 lock2d_rows, bool bottom_up);

    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfBufferObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;
    [[nodiscard]] u32 lock(Marshaler& m, GuestAddr& data) override;
    u32 unlock(Marshaler& m) override;
    [[nodiscard]] u32 set_current_length(u32 n) override;

    [[nodiscard]] GuestAddr object() const { return m_object; }

protected:
    /// The object's own lock: data address and pitch, or its failure.
    [[nodiscard]] virtual u32 object_lock(Marshaler& m, bool write, GuestAddr& data, i32& pitch) = 0;
    virtual void object_unlock(Marshaler& m) = 0;

    GuestAddr m_object;

private:
    enum class Nest { None, Lock1D, Lock2D };
    [[nodiscard]] u32 enter(Marshaler& m, Nest kind, bool write);
    [[nodiscard]] u32 leave(Marshaler& m, Nest kind);
    /// Object rows <-> contiguous form at @p contiguous (flipped bottom-up).
    [[nodiscard]] bool to_contiguous(Marshaler& m, GuestAddr surface, i32 pitch, GuestAddr contiguous) const;
    [[nodiscard]] bool from_contiguous(Marshaler& m, GuestAddr surface, i32 pitch, GuestAddr contiguous) const;
    [[nodiscard]] u32 contiguous_copy(Marshaler& m, GuestAddr buf, u32 len, bool to);
    [[nodiscard]] u32 copy2d_to(Marshaler& m, GuestAddr dest);
    [[nodiscard]] u32 lock2d_size(Marshaler& m, GuestAddr scan0, GuestAddr pitch, GuestAddr start, GuestAddr length);
    [[nodiscard]] u32 get_service(Marshaler& m, GuestAddr service, GuestAddr riid, GuestAddr out);

    std::vector<Plane> m_planes;
    u32 m_lock2d_rows;  ///< Lock2DSize length = pitch * this
    bool m_bottom_up;
    std::recursive_mutex m_mu;
    Nest m_nest{Nest::None};
    u32 m_depth{0};
    GuestAddr m_bits{0};  ///< the object's data while a nest holds its lock
    i32 m_pitch{0};
    GuestAddr m_shadow{0};  ///< the 1D Lock's contiguous copy
};

/// MFCreateDXSurfaceBuffer(REFIID riid, IUnknown* punkSurface, BOOL fBottomUpWhenLinear,
/// IMFMediaBuffer** ppBuffer).
[[nodiscard]] u32 mf_create_dx_surface_buffer(MfRuntime& rt, Marshaler& m, GuestAddr riid, GuestAddr surface,
                                              bool bottom_up, GuestAddr out);
/// MFCreateWICBitmapBuffer(REFIID riid, IUnknown* punkSurface, IMFMediaBuffer** ppBuffer).
[[nodiscard]] u32 mf_create_wic_bitmap_buffer(MfRuntime& rt, Marshaler& m, GuestAddr riid, GuestAddr bitmap,
                                              GuestAddr out);

}  // namespace vitreo::winapi::mfplat
