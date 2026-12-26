// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_dxgi_buffer.hpp
/// @brief IMFDXGIBuffer over a D3D11 texture subresource:
/// MFCreateDXGISurfaceBuffer and the media buffer it returns (IMFMediaBuffer,
/// IMF2DBuffer, IMF2DBuffer2, IMFDXGIBuffer), and the
/// MFMapDX9FormatToDXGIFormat / MFMapDXGIFormatToDX9Format tables. Staged for
/// M7 (create_mfplat_dxgi_exports).
///
/// Contract sources: Learn IMFDXGIBuffer (each method),
/// MFCreateDXGISurfaceBuffer, IMF2DBuffer / IMF2DBuffer2,
/// MFMapDX9FormatToDXGIFormat / MFMapDXGIFormatToDX9Format; SDK 10.0.26100
/// mfobjects.h / mfapi.h; and the rows Learn leaves open, recorded on
/// winoracle (mf_dxgi_probe "== IMFDXGIBuffer", mf_m4_dxgi_probe
/// "== DXGI buffer more" / "P010" / "storage", "== Format maps"):
///  - riid must be IID_ID3D11Texture2D (E_INVALIDARG otherwise); a NULL
///    surface E_POINTER; a non-texture E_NOINTERFACE; a bottom-up planar
///    format MF_E_INVALIDMEDIATYPE; any subresource index is accepted;
///  - the buffer holds one texture reference; GetResource is the texture's
///    QueryInterface; SetUnknown / GetUnknown are the buffer's own store
///    (not the texture's private data);
///  - max length = the subresource's contiguous size; the current length is
///    0 until a lock and the maximum after one; SetCurrentLength takes any
///    value and a Lock reports the maximum again;
///  - Lock2D pitch = row bytes (positive, also for a bottom-up buffer),
///    IsContiguousFormat FALSE; a 1D Lock of a bottom-up buffer is the image
///    bottom row first; Lock while Lock2D is held MF_E_INVALIDREQUEST,
///    Lock2D while Lock is held MF_E_UNEXPECTED; an unbalanced unlock and
///    GetScanline0AndPitch unlocked HRESULT_FROM_WIN32(ERROR_WAS_UNLOCKED);
///  - the shadow lives as long as the buffer: a read lock refreshes it from
///    the texture, Lock2DSize(Write) does not (it sees the previous
///    contents), and the last unlock of a nest writes it back unless every
///    lock of the nest was Lock2DSize(Read).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_d3d11_bridge.hpp"

#include <mutex>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline mfplat {

class MfDxgiBuffer final : public MfBufferObject {
public:
    static constexpr MfKind kKind = MfKind::DxgiBuffer;
    /// Takes over one reference on @p texture (the ID3D11Texture2D cell),
    /// released at final release.
    MfDxgiBuffer(MfRuntime& rt, GuestAddr texture, u32 subresource, const MfTextureDesc& desc, bool bottom_up,
                 u32 row_bytes, u32 rows, bool sub_exists);

    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfBufferObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    // IMFMediaBuffer::Lock / Unlock (MfBuffers::lock_any uses these too).
    [[nodiscard]] u32 lock(Marshaler& m, GuestAddr& data) override;
    u32 unlock(Marshaler& m) override;
    [[nodiscard]] u32 set_current_length(u32 n) override;

    [[nodiscard]] GuestAddr texture() const { return m_texture; }
    [[nodiscard]] u32 subresource() const { return m_sub; }
    [[nodiscard]] u32 pitch() const { return m_row_bytes; }

private:
    enum class Nest { None, Lock1D, Lock2D };
    /// Opens or joins a lock nest; @p read: refresh the shadow when the nest
    /// opens; @p write: the nest writes back.
    [[nodiscard]] u32 enter(Marshaler& m, Nest kind, bool read, bool write);
    [[nodiscard]] u32 leave(Marshaler& m, Nest kind);
    [[nodiscard]] bool ensure_shadow();
    [[nodiscard]] u32 refresh(Marshaler& m, bool flipped);  // texture -> shadow
    [[nodiscard]] u32 store(Marshaler& m, bool flipped);    // shadow -> texture
    [[nodiscard]] u32 lock2d_size(Marshaler& m, u32 flags, GuestAddr scan0, GuestAddr pitch, GuestAddr start,
                                  GuestAddr length);
    [[nodiscard]] u32 copy2d_to(Marshaler& m, GuestAddr dest);
    [[nodiscard]] u32 contiguous_copy_to(Marshaler& m, GuestAddr dst, u32 len);
    [[nodiscard]] u32 contiguous_copy_from(Marshaler& m, GuestAddr src, u32 len);
    [[nodiscard]] u32 set_unknown(Marshaler& m, GuestAddr key, GuestAddr unk);
    [[nodiscard]] u32 get_unknown(Marshaler& m, GuestAddr key, GuestAddr riid, GuestAddr out);
    [[nodiscard]] MfD3D11Bridge* bridge() const { return m_rt.services.d3d11.get(); }

    GuestAddr m_texture;
    u32 m_sub;
    MfTextureDesc m_desc;
    bool m_bottom_up;
    u32 m_row_bytes;
    u32 m_rows;
    bool m_sub_exists;  // the index names a subresource the texture has
    std::recursive_mutex m_mu;  // the lock nest; guest calls are made without it where possible
    Nest m_nest{Nest::None};
    u32 m_depth{0};
    bool m_nest_writes{false};
    std::vector<std::pair<MfGuid, GuestAddr>> m_unknowns;  // SetUnknown store, one reference each
};

/// MFCreateDXGISurfaceBuffer(REFIID riid, IUnknown* punkSurface, UINT uSubresourceIndex,
/// BOOL fBottomUpWhenLinear, IMFMediaBuffer** ppBuffer).
[[nodiscard]] u32 mf_create_dxgi_surface_buffer(MfRuntime& rt, Marshaler& m, GuestAddr riid, GuestAddr surface,
                                                u32 subresource, bool bottom_up, GuestAddr out);
/// The same for host callers (sample allocator, decoders): @p texture is an
/// ID3D11Texture2D the caller holds; the buffer takes its own reference.
/// Writes the IMFMediaBuffer cell to @p cell.
[[nodiscard]] u32 mf_create_dxgi_buffer_host(MfRuntime& rt, Marshaler& m, GuestAddr texture, u32 subresource,
                                             GuestAddr& cell);

/// MFMapDX9FormatToDXGIFormat / MFMapDXGIFormatToDX9Format (0 when unmapped).
[[nodiscard]] u32 mf_map_dx9_to_dxgi(u32 dx9);
[[nodiscard]] u32 mf_map_dxgi_to_dx9(u32 dxgi);

}  // namespace vitreo::winapi::mfplat
