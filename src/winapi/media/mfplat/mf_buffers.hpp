// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_buffers.hpp
/// @brief Media Foundation media buffers: system-memory IMFMediaBuffer
/// (MFCreateMemoryBuffer, MFCreateAlignedMemoryBuffer), the wrapper buffer
/// (MFCreateMediaBufferWrapper), the DMO IMediaBuffer over an MF buffer
/// (MFCreateLegacyMediaBufferOnMFMediaBuffer), and access to any
/// IMFMediaBuffer (Vitreo's or the guest's) for the components that consume
/// buffers (samples, 2D copies).
///
/// Contract sources: Learn IMFMediaBuffer::Lock/Unlock/GetCurrentLength/
/// SetCurrentLength/GetMaxLength, MFCreateMemoryBuffer,
/// MFCreateAlignedMemoryBuffer (MF_n_BYTE_ALIGNMENT masks, mfapi.h),
/// MFCreateMediaBufferWrapper, MFCreateLegacyMediaBufferOnMFMediaBuffer,
/// IMediaBuffer (mediaobj.h: SetLength, GetMaxLength, GetBufferAndLength);
/// recordings mf_core_probe{64,32}.expected sections "IMFMediaBuffer",
/// "MFCreateAlignedMemoryBuffer" and the wrapper / legacy rows of
/// "Work queues" (tools/oracle_probe/mf_core_probe.c).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_image_layout.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <atomic>
#include <memory>
#include <mutex>

namespace vitreo::winapi::inline mfplat {

/// Base of every IMFMediaBuffer Vitreo implements.
class MfBufferObject : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::Buffer;
    explicit MfBufferObject(MfRuntime& rt) : m_rt(rt) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;

    /// IMFMediaBuffer::Lock: the guest address of the data the caller may
    /// read and write until Unlock. Nests; S_OK or a failure HRESULT.
    [[nodiscard]] virtual u32 lock(Marshaler& m, GuestAddr& data);
    /// IMFMediaBuffer::Unlock: never fails, even unbalanced (recorded).
    virtual u32 unlock(Marshaler& m);
    [[nodiscard]] u32 current_length() const { return m_cur.load(); }
    [[nodiscard]] u32 max_length() const { return m_max; }
    /// The pcbMaxLength Lock reports (a 2D buffer reports its contiguous
    /// copy's length, recorded "2D NV12 176x144 Lock outputs: max=38016").
    [[nodiscard]] virtual u32 lock_max_length() const { return m_max; }
    /// SetCurrentLength: E_INVALIDARG above the maximum (length unchanged).
    [[nodiscard]] virtual u32 set_current_length(u32 n);

protected:
    MfRuntime& m_rt;
    GuestAddr m_data{0};
    u32 m_max{0};
    std::atomic<u32> m_cur{0};
    std::atomic<u32> m_locks{0};
};

/// System-memory buffer: storage from MfPlatServices::heap_alloc.
class MfMemoryBuffer final : public MfBufferObject {
public:
    MfMemoryBuffer(MfRuntime& rt, GuestAddr data, u32 max) : MfBufferObject(rt) {
        m_data = data;
        m_max = max;
    }
    void on_final_release(Marshaler& m) override;
    [[nodiscard]] GuestAddr data() const { return m_data; }
};

/// MFCreateMediaBufferWrapper: a window of another IMFMediaBuffer.
class MfWrapperBuffer final : public MfBufferObject {
public:
    MfWrapperBuffer(MfRuntime& rt, GuestAddr parent, u32 offset, u32 length);
    [[nodiscard]] u32 lock(Marshaler& m, GuestAddr& data) override;
    u32 unlock(Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

private:
    GuestAddr m_parent;
    u32 m_offset;
};

/// MFCreate2DMediaBuffer: IMFMediaBuffer + IMF2DBuffer2 over one surface.
/// Recorded: Lock() hands out a separate contiguous copy (lock=foreign,
/// vis=none) written back at the last Unlock (wb=), in memory row order;
/// Lock while Lock2D is held is MF_E_INVALIDREQUEST, Lock2D while Lock is
/// held MF_E_UNEXPECTED; any lock makes the current length the contiguous
/// length.
class MfBuffer2D final : public MfBufferObject {
public:
    static constexpr MfKind kKind = MfKind::Buffer2D;
    MfBuffer2D(MfRuntime& rt, GuestAddr data, Mf2DGeometry g, u32 width, u32 height);
    [[nodiscard]] bool is_kind(MfKind k) const override {
        return k == kKind || MfBufferObject::is_kind(k);
    }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    [[nodiscard]] u32 lock(Marshaler& m, GuestAddr& data) override;
    u32 unlock(Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    [[nodiscard]] u32 lock_max_length() const override { return m_g.contiguous_length; }
    [[nodiscard]] const Mf2DGeometry& geometry() const { return m_g; }
    [[nodiscard]] GuestAddr base() const { return m_data; }
    [[nodiscard]] u32 height() const { return m_height; }
    /// Surface <-> contiguous form (memory row order, planes in order).
    [[nodiscard]] bool to_contiguous(Marshaler& m, GuestAddr dst) const;
    [[nodiscard]] bool from_contiguous(Marshaler& m, GuestAddr src) const;

private:
    [[nodiscard]] u32 lock2d(Marshaler& m, GuestAddr pscan0, GuestAddr ppitch);
    Mf2DGeometry m_g;
    u32 m_width;
    u32 m_height;
    std::mutex m_state;
    u32 m_lock2d{0};
    GuestAddr m_shadow{0};
};

/// The DMO IMediaBuffer of MFCreateLegacyMediaBufferOnMFMediaBuffer.
class MfLegacyBuffer final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::LegacyBuffer;
    MfLegacyBuffer(MfRuntime& rt, GuestAddr sample, GuestAddr buffer, u32 offset)
        : m_rt(rt), m_sample(sample), m_buffer(buffer), m_offset(offset) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] std::optional<u32> query_forward(Marshaler& m, const MfGuid& iid,
                                                   GuestAddr riid, GuestAddr out) override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

private:
    MfRuntime& m_rt;
    GuestAddr m_sample;
    GuestAddr m_buffer;
    u32 m_offset;
    std::mutex m_mutex;
    bool m_locked{false};
    GuestAddr m_data{0};
    std::optional<u32> m_length;  ///< the last SetLength value
};

/// Factories and cross-object buffer access.
class MfBuffers {
public:
    explicit MfBuffers(MfRuntime& rt) : m_rt(rt) {}

    /// Default storage alignment of MFCreateMemoryBuffer (recorded align16=1
    /// for buffers from media types).
    static constexpr u32 kDefaultAlign = 16;

    [[nodiscard]] u32 create_memory(Marshaler& m, u32 max, GuestAddr out);
    /// MFCreateAlignedMemoryBuffer: @p align_mask is MF_n_BYTE_ALIGNMENT (n-1).
    [[nodiscard]] u32 create_aligned(Marshaler& m, u32 max, u32 align_mask, GuestAddr out);
    [[nodiscard]] u32 create_wrapper(Marshaler& m, GuestAddr parent, u32 offset, u32 length,
                                     GuestAddr out);
    [[nodiscard]] u32 create_legacy(Marshaler& m, GuestAddr sample, GuestAddr buffer, u32 offset,
                                    GuestAddr out);
    /// MFCreate2DMediaBuffer(dwWidth, dwHeight, dwFourCC, fBottomUp, ppBuffer).
    [[nodiscard]] u32 create_2d(Marshaler& m, u32 w, u32 h, u32 fourcc, bool bottom_up, GuestAddr out);
    /// MFCreateMediaBufferFromMediaType(pMediaType, llDuration, dwMinLength,
    /// dwMinAlignment, ppBuffer); every rule from mf_m1_addenda_probe
    /// "Buffer from type audio grid" / "Buffer from type video grid".
    [[nodiscard]] u32 create_from_media_type(Marshaler& m, GuestAddr type, i64 duration, u32 min_length,
                                             u32 min_alignment, GuestAddr out);
    /// MFCopyImage: row copy, S_OK (recorded rows).
    [[nodiscard]] u32 copy_image(Marshaler& m, GuestAddr dst, i32 dst_pitch, GuestAddr src,
                                 i32 src_pitch, u32 width_bytes, u32 lines);
    /// MFHeapAlloc(nSize, dwFlags, pszFile, line, eat): HeapAlloc semantics
    /// (dwFlags HEAP_ZERO_MEMORY zeroes; file, line and EAllocationType do not
    /// change behaviour, recorded for every type and 7). Recorded: size 0 is a
    /// valid block; SIZE_MAX is NULL; alignment is the heap's (16 x64, 8 x86).
    [[nodiscard]] GuestAddr heap_alloc(Marshaler& m, u64 size, u32 flags);
    /// MFHeapFree(pv): NULL is a no-op (recorded).
    void heap_free(GuestAddr p);
    /// A host-side memory buffer (samples' ConvertToContiguousBuffer).
    [[nodiscard]] std::shared_ptr<MfMemoryBuffer> new_memory(Marshaler& m, u32 max, u32 align);

    [[nodiscard]] std::shared_ptr<MfBufferObject> find(GuestAddr cell) const {
        return m_rt.table.find_as<MfBufferObject>(cell);
    }

    // ---- any IMFMediaBuffer: Vitreo's directly, the guest's through its vtable
    [[nodiscard]] u32 lock_any(Marshaler& m, GuestAddr buffer, GuestAddr& data, u32* max, u32* cur);
    u32 unlock_any(Marshaler& m, GuestAddr buffer);
    [[nodiscard]] u32 current_length_any(Marshaler& m, GuestAddr buffer, u32& cur);
    [[nodiscard]] u32 max_length_any(Marshaler& m, GuestAddr buffer, u32& max);
    [[nodiscard]] u32 set_current_length_any(Marshaler& m, GuestAddr buffer, u32 cur);

private:
    MfRuntime& m_rt;
};

} // namespace vitreo::winapi::mfplat
