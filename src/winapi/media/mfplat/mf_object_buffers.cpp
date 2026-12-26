// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_object_buffers.hpp"

#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "vitreo/graphics_iids.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <utility>

namespace vitreo::winapi::inline mfplat {

using namespace mfdxgi;

namespace {

constexpr u32 kENotImpl = 0x80004001u;
constexpr u32 kMfEUnsupportedService = 0xc00d36bau;  // MF_E_UNSUPPORTED_SERVICE

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }
[[nodiscard]] u32 align4(u32 v) { return (v + 3u) & ~3u; }

void unimplemented_once(const char* what) {
    static std::mutex mu;
    static std::vector<std::string> said;
    std::lock_guard<std::mutex> lock(mu);
    if (std::find(said.begin(), said.end(), what) != said.end()) return;
    said.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat.dll!%s\n", what);
}

// wincodec.h IID_IWICBitmap {00000121-a8f2-4877-ba0a-fd2b6645fb94}.
constexpr MfGuid kIidIWICBitmap = mf_guid(0x00000121, 0xa8f2, 0x4877, 0xba, 0x0a, 0xfd, 0x2b, 0x66, 0x45, 0xfb, 0x94);

// Vtable slots (d3d9.h, wincodec.h).
constexpr u32 kSurfaceGetDesc = 12, kSurfaceLockRect = 13, kSurfaceUnlockRect = 14;
constexpr u32 kWicGetSize = 3, kWicGetPixelFormat = 4, kWicLock = 8;
constexpr u32 kWicLockGetStride = 4, kWicLockGetDataPointer = 5;
constexpr u32 kWicBitmapLockRead = 1, kWicBitmapLockWrite = 2;  // WICBitmapLockFlags

using Plane = MfObjectBuffer::Plane;

struct Layout {
    std::vector<Plane> planes;
    u32 lock2d_rows{0};
    bool planar{false};
};

Layout packed(u32 bpp, u32 w, u32 h) { return {{Plane{0, 1, 1, 1, align4(w * bpp), h}}, h, false}; }

/// NV12 / P010: a Y plane, then interleaved UV at half height (Learn
/// "Recommended 8-Bit YUV Formats", "10-bit and 16-bit YUV").
Layout semi_planar(u32 bps, u32 w, u32 h) {
    const u32 ch = (h + 1) / 2;
    return {{Plane{0, 1, 1, 1, w * bps, h}, Plane{h, 1, 1, 1, ((w + 1) & ~1u) * bps, ch}}, h + ch, true};
}

/// YV12: Y, then V and U at half width, half height and half pitch.
Layout yv12(u32 w, u32 h) {
    const u32 cw = (w + 1) / 2, ch = (h + 1) / 2;
    return {{Plane{0, 1, 1, 1, w, h}, Plane{h, 1, 1, 2, cw, ch}, Plane{2 * h + ch, 2, 1, 2, cw, ch}}, h + ch, true};
}

constexpr u32 fourcc(char a, char b, char c, char d) {
    return u32(u8(a)) | u32(u8(b)) << 8 | u32(u8(c)) << 16 | u32(u8(d)) << 24;
}

/// The layout of a D3DFORMAT (d3d9types.h element sizes); nullopt where none is known.
std::optional<Layout> d3d9_layout(u32 format, u32 w, u32 h) {
    switch (format) {
        case 20: return packed(3, w, h);                                           // R8G8B8
        case 21: case 22: case 31: case 32: case 33: case 34: case 35: return packed(4, w, h);
        case 23: case 24: case 25: case 26: case 29: case 30: return packed(2, w, h);  // 16-bit RGB
        case 27: case 28: return packed(1, w, h);                                  // R3G3B2, A8
        case 36: return packed(8, w, h);                                           // A16B16G16R16
        case 40: return packed(2, w, h);                                           // A8P8
        case 41: case 50: case 52: return packed(1, w, h);                         // P8, L8, A4L4
        case 51: case 60: case 61: case 81: case 111: case 117: return packed(2, w, h);
        case 62: case 63: case 64: case 67: case 112: case 114: return packed(4, w, h);
        case 110: case 113: case 115: return packed(8, w, h);
        case 116: return packed(16, w, h);                                         // A32B32G32R32F
        case fourcc('Y', 'U', 'Y', '2'): case fourcc('U', 'Y', 'V', 'Y'): return packed(2, w, h);
        case fourcc('A', 'Y', 'U', 'V'): return packed(4, w, h);
        case fourcc('N', 'V', '1', '2'): return semi_planar(1, w, h);
        case fourcc('P', '0', '1', '0'): return semi_planar(2, w, h);
        case fourcc('Y', 'V', '1', '2'): return yv12(w, h);
        default: return std::nullopt;
    }
}

/// Bytes per pixel of the WIC formats Windows' MFCreateWICBitmapBuffer accepts (recorded).
u32 wic_bpp(const MfGuid& f) {
    const MfGuid base = mf_guid(0x6fddc324, 0x4e03, 0x4bfe, 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x00);
    MfGuid tail = f;
    tail.data4[7] = 0;
    if (tail == base) {
        switch (f.data4[7]) {
            case 0x08: return 1;                         // 8bppGray
            case 0x0b: return 2;                         // 16bppGray
            case 0x0e: case 0x0f: case 0x10: return 4;   // 32bppBGR, 32bppBGRA, 32bppPBGRA
            case 0x16: case 0x3a: return 8;              // 64bppRGBA, 64bppRGBAHalf
            default: return 0;
        }
    }
    if (f == mf_guid(0xd98c6b95, 0x3efe, 0x47d6, 0xbb, 0x25, 0xeb, 0x17, 0x48, 0xab, 0x0c, 0xf1)) return 4;  // 32bppRGB
    if (f == mf_guid(0xf5c7ad2d, 0x6a8d, 0x43dd, 0xa7, 0xa8, 0xa2, 0x99, 0x35, 0x26, 0x1a, 0xe9)) return 4;  // 32bppRGBA
    return 0;
}

[[nodiscard]] i64 at_pitch(i32 pitch, u32 num, u32 den) { return static_cast<i64>(pitch) * num / static_cast<i64>(den); }

/// QueryInterface @p object for @p iid; the interface (one reference) or 0 with the HRESULT.
u32 query_iid(MfRuntime& rt, Marshaler& m, GuestAddr object, const MfGuid& iid, GuestAddr& got) {
    got = 0;
    const GuestAddr st = rt.task_alloc(24);
    if (st == 0) return kEOutOfMemory;
    u32 hr = kEOutOfMemory;
    if (MfAttributeStore::write_guid(m, st, iid)) {
        (void)m.write_ptr(st + 16, 0);
        hr = rt.query(m, object, st, st + 16);
        if (hr == kSOk) got = static_cast<GuestAddr>(m.read_ptr(st + 16).value_or(0));
    }
    rt.task_free(st);
    if (hr == kSOk && got == 0) hr = kENoInterface;
    return hr;
}

// ---------------------------------------------------------------------------
// The two object kinds
// ---------------------------------------------------------------------------

class MfD3D9ObjectBuffer final : public MfObjectBuffer {
public:
    using MfObjectBuffer::MfObjectBuffer;

protected:
    u32 object_lock(Marshaler& m, bool write, GuestAddr& data, i32& pitch) override {
        (void)write;
        // LockRect(D3DLOCKED_RECT* pLockedRect, const RECT* pRect, DWORD Flags):
        // the whole surface. D3DLOCKED_RECT {INT Pitch; void* pBits}.
        const GuestAddr lr = m_rt.task_alloc(16);
        if (lr == 0) return kEOutOfMemory;
        (void)m.write_u64(lr, 0);
        (void)m.write_u64(lr + 8, 0);
        const u64 args[4] = {m_object, lr, 0, 0};
        const u32 hr = m_rt.call(m, m_object, kSurfaceLockRect, args, 4);
        pitch = static_cast<i32>(m.read_u32(lr).value_or(0));
        data = static_cast<GuestAddr>(m.read_ptr(lr + (m.cpu_is_64bit() ? 8u : 4u)).value_or(0));
        m_rt.task_free(lr);
        return hr;
    }
    void object_unlock(Marshaler& m) override {
        const u64 args[1] = {m_object};
        (void)m_rt.call(m, m_object, kSurfaceUnlockRect, args, 1);
    }
};

class MfWicObjectBuffer final : public MfObjectBuffer {
public:
    MfWicObjectBuffer(MfRuntime& rt, GuestAddr object, std::vector<Plane> planes, u32 rows, u32 w, u32 h)
        : MfObjectBuffer(rt, object, std::move(planes), rows, false), m_w(w), m_h(h) {}

protected:
    u32 object_lock(Marshaler& m, bool write, GuestAddr& data, i32& pitch) override {
        // Lock(const WICRect* prcLock, DWORD flags, IWICBitmapLock** ppILock):
        // the whole bitmap; then the lock's stride and data pointer.
        const GuestAddr st = m_rt.task_alloc(40);
        if (st == 0) return kEOutOfMemory;
        (void)m.write_u32(st, 0);
        (void)m.write_u32(st + 4, 0);
        (void)m.write_u32(st + 8, m_w);
        (void)m.write_u32(st + 12, m_h);
        (void)m.write_u64(st + 16, 0);
        const u32 flags = kWicBitmapLockRead | (write ? kWicBitmapLockWrite : 0u);
        const u64 args[4] = {m_object, st, flags, st + 16};
        u32 hr = m_rt.call(m, m_object, kWicLock, args, 4);
        const GuestAddr lk = static_cast<GuestAddr>(m.read_ptr(st + 16).value_or(0));
        if (!failed(hr) && lk == 0) hr = kEPointer;
        if (!failed(hr)) {
            (void)m.write_u64(st + 24, 0);
            (void)m.write_u64(st + 32, 0);
            const u64 sa[2] = {lk, st + 24};
            hr = m_rt.call(m, lk, kWicLockGetStride, sa, 2);
            if (!failed(hr)) {
                const u64 da[3] = {lk, st + 28, st + 32};
                hr = m_rt.call(m, lk, kWicLockGetDataPointer, da, 3);
            }
            pitch = static_cast<i32>(m.read_u32(st + 24).value_or(0));
            data = static_cast<GuestAddr>(m.read_ptr(st + 32).value_or(0));
            if (failed(hr)) (void)m_rt.release(m, lk);
            else m_lock = lk;
        }
        m_rt.task_free(st);
        return hr;
    }
    void object_unlock(Marshaler& m) override { (void)m_rt.release(m, std::exchange(m_lock, 0)); }

private:
    u32 m_w, m_h;
    GuestAddr m_lock{0};  ///< the IWICBitmapLock a nest holds
};

}  // namespace

// ---------------------------------------------------------------------------
// MfObjectBuffer
// ---------------------------------------------------------------------------

MfObjectBuffer::MfObjectBuffer(MfRuntime& rt, GuestAddr object, std::vector<Plane> planes, u32 lock2d_rows,
                               bool bottom_up)
    : MfBufferObject(rt), m_object(object), m_planes(std::move(planes)), m_lock2d_rows(lock2d_rows),
      m_bottom_up(bottom_up) {
    u64 n = 0;
    for (const Plane& p : m_planes) n += u64{p.row_bytes} * p.rows;
    m_max = static_cast<u32>(n);
    m_cur = 0;  // recorded "current=0" until a lock
}

std::optional<MfIface> MfObjectBuffer::query(const MfGuid& iid) const {
    // Recorded "QI: IMF2DBuffer=0 IMF2DBuffer2=0 IMFDXGIBuffer=80004002 IMFGetService=0".
    if (iid == MfObjectTable::iid(MfIface::MediaBuffer)) return MfIface::MediaBuffer;
    if (iid == kIidIMF2DBuffer || iid == kIidIMF2DBuffer2) return MfIface::Buffer2D2;
    if (iid == MfObjectTable::iid(MfIface::GetService)) return MfIface::GetService;
    return std::nullopt;
}

void MfObjectBuffer::on_final_release(Marshaler& m) {
    // Recorded: a lock left on the object stays (the surface stayed locked
    // after the buffer's last release); only the reference goes.
    if (m_shadow != 0 && m_rt.services.heap_free) m_rt.services.heap_free(m_shadow);
    m_shadow = 0;
    m_rt.release(m, std::exchange(m_object, 0));
}

bool MfObjectBuffer::to_contiguous(Marshaler& m, GuestAddr surface, i32 pitch, GuestAddr contiguous) const {
    std::vector<u8> row;
    u64 done = 0;
    for (const Plane& p : m_planes) {
        const i64 base = at_pitch(pitch, p.offset_num, p.offset_den);
        const i64 pp = at_pitch(pitch, p.pitch_num, p.pitch_den);
        const u32 n = static_cast<u32>(std::min<i64>(p.row_bytes, pp < 0 ? -pp : pp));
        row.assign(p.row_bytes, 0);
        for (u32 r = 0; r < p.rows; ++r) {
            const u32 src_row = m_bottom_up ? p.rows - 1 - r : r;
            if (m.memory().read_bytes(static_cast<GuestAddr>(surface + base + pp * src_row), row.data(), n).is_err())
                return false;
            if (m.memory().write_bytes(contiguous + done, row.data(), p.row_bytes).is_err()) return false;
            done += p.row_bytes;
        }
    }
    return true;
}

bool MfObjectBuffer::from_contiguous(Marshaler& m, GuestAddr surface, i32 pitch, GuestAddr contiguous) const {
    std::vector<u8> row;
    u64 done = 0;
    for (const Plane& p : m_planes) {
        const i64 base = at_pitch(pitch, p.offset_num, p.offset_den);
        const i64 pp = at_pitch(pitch, p.pitch_num, p.pitch_den);
        const u32 n = static_cast<u32>(std::min<i64>(p.row_bytes, pp < 0 ? -pp : pp));
        row.resize(p.row_bytes);
        for (u32 r = 0; r < p.rows; ++r) {
            const u32 dst_row = m_bottom_up ? p.rows - 1 - r : r;
            if (m.memory().read_bytes(contiguous + done, row.data(), p.row_bytes).is_err()) return false;
            if (m.memory().write_bytes(static_cast<GuestAddr>(surface + base + pp * dst_row), row.data(), n).is_err())
                return false;
            done += p.row_bytes;
        }
    }
    return true;
}

u32 MfObjectBuffer::enter(Marshaler& m, Nest kind, bool write) {
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    if (m_nest != Nest::None && m_nest != kind) {
        // Recorded: Lock while Lock2D held MF_E_INVALIDREQUEST; Lock2D while Lock held MF_E_UNEXPECTED.
        return kind == Nest::Lock1D ? kMfEInvalidRequest : kMfEUnexpected;
    }
    if (m_nest == Nest::None) {
        if (kind == Nest::Lock1D && m_shadow == 0) {
            if (!m_rt.services.heap_alloc) return kEOutOfMemory;
            m_shadow = m_rt.services.heap_alloc(m_max == 0 ? 1u : m_max, 16);
            if (m_shadow == 0) return kEOutOfMemory;
        }
        GuestAddr bits = 0;
        i32 pitch = 0;
        // Recorded: the object's failure as is ("Lock2D -> 8876086c", "88982f0d").
        if (const u32 hr = object_lock(m, write, bits, pitch); failed(hr)) return hr;
        if (kind == Nest::Lock1D && !to_contiguous(m, bits, pitch, m_shadow)) {
            object_unlock(m);
            return kEPointer;
        }
        m_bits = bits;
        m_pitch = pitch;
        m_nest = kind;
        m_depth = 0;
    }
    ++m_depth;
    m_cur = m_max;  // recorded "Lock -> max=8192 current=8192"
    return kSOk;
}

u32 MfObjectBuffer::leave(Marshaler& m, Nest kind) {
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    if (m_nest != kind || m_depth == 0) return kHrWasUnlocked;  // recorded "Unlock(2D) unbalanced -> 800702cb"
    if (--m_depth != 0) return kSOk;
    u32 hr = kSOk;
    if (kind == Nest::Lock1D && !from_contiguous(m, m_bits, m_pitch, m_shadow)) hr = kEPointer;  // recorded write-back
    object_unlock(m);
    m_nest = Nest::None;
    m_bits = 0;
    m_pitch = 0;
    return hr;
}

u32 MfObjectBuffer::lock(Marshaler& m, GuestAddr& data) {
    data = 0;
    const u32 hr = enter(m, Nest::Lock1D, true);
    if (failed(hr)) return hr;
    data = m_shadow;
    return kSOk;
}

u32 MfObjectBuffer::unlock(Marshaler& m) { return leave(m, Nest::Lock1D); }

u32 MfObjectBuffer::set_current_length(u32 n) {
    m_cur = n;  // recorded "SetCurrentLength(max+1) -> 00000000", current = max+1
    return kSOk;
}

u32 MfObjectBuffer::contiguous_copy(Marshaler& m, GuestAddr buf, u32 len, bool to) {
    if (len < m_max) return kEInvalidArg;  // recorded "ContiguousCopyTo(short) / From(short) -> 80070057"
    if (buf == 0) return kEPointer;
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    if (!to) m_cur = m_max;
    if (m_nest == Nest::Lock1D) {
        std::vector<u8> bytes(m_max);
        const GuestAddr src = to ? m_shadow : buf, dst = to ? buf : m_shadow;
        if (m.memory().read_bytes(src, bytes.data(), bytes.size()).is_err() ||
            m.memory().write_bytes(dst, bytes.data(), bytes.size()).is_err())
            return kEPointer;
        return kSOk;
    }
    const bool own = m_nest == Nest::None;
    GuestAddr bits = m_bits;
    i32 pitch = m_pitch;
    if (own) {
        if (const u32 hr = object_lock(m, !to, bits, pitch); failed(hr)) return hr;  // recorded "-> 8876086c"
    }
    const bool ok = to ? to_contiguous(m, bits, pitch, buf) : from_contiguous(m, bits, pitch, buf);
    if (own) object_unlock(m);
    return ok ? kSOk : kEPointer;
}

u32 MfObjectBuffer::copy2d_to(Marshaler& m, GuestAddr dest) {
    if (dest == 0) return kEInvalidArg;
    auto own2d = m_rt.table.find_as<MfBuffer2D>(dest);
    u32 dlen = 0;
    if (own2d) {
        dlen = own2d->geometry().contiguous_length;
    } else {
        // IMF2DBuffer::GetContiguousLength (slot 7) of any other IMF2DBuffer.
        const GuestAddr st = m_rt.task_alloc(8);
        if (st == 0) return kEOutOfMemory;
        (void)m.write_u32(st, 0);
        const u64 args[2] = {dest, st};
        const u32 hr = m_rt.call(m, dest, 7, args, 2);
        dlen = m.read_u32(st).value_or(0);
        m_rt.task_free(st);
        if (failed(hr)) return hr;
    }
    if (dlen < m_max) return kEInvalidArg;  // recorded "Copy2DTo(2D RGB32 32x32 contiguous=4096) -> 80070057"
    if (const u32 hr = enter(m, Nest::Lock2D, false); failed(hr)) return hr;
    GuestAddr dbits = 0;
    i32 dpitch = 0;
    GuestAddr stage = 0;
    u32 hr = kSOk;
    if (own2d) {
        dbits = own2d->base() + own2d->geometry().scan0_offset;
        dpitch = own2d->geometry().pitch;
    } else {
        // IMF2DBuffer::Lock2D (3) / Unlock2D (4).
        stage = m_rt.task_alloc(16);
        if (stage == 0) {
            hr = kEOutOfMemory;
        } else {
            (void)m.write_u64(stage, 0);
            (void)m.write_u64(stage + 8, 0);
            const u64 args[3] = {dest, stage, stage + 8};
            hr = m_rt.call(m, dest, 3, args, 3);
            dbits = static_cast<GuestAddr>(m.read_ptr(stage).value_or(0));
            dpitch = static_cast<i32>(m.read_u32(stage + 8).value_or(0));
        }
    }
    if (!failed(hr)) {
        // Scanline by scanline (recorded: a bottom-up source's scanline 0
        // lands in the destination's scanline 0).
        std::vector<u8> row;
        for (const Plane& p : m_planes) {
            const i64 sb = at_pitch(m_pitch, p.offset_num, p.offset_den), sp = at_pitch(m_pitch, p.pitch_num, p.pitch_den);
            const i64 db = at_pitch(dpitch, p.offset_num, p.offset_den), dp = at_pitch(dpitch, p.pitch_num, p.pitch_den);
            const i64 lim = std::min(sp < 0 ? -sp : sp, dp < 0 ? -dp : dp);
            const u32 n = static_cast<u32>(std::min<i64>(p.row_bytes, lim));
            row.resize(n);
            for (u32 r = 0; r < p.rows && !failed(hr); ++r) {
                if (m.memory().read_bytes(static_cast<GuestAddr>(m_bits + sb + sp * r), row.data(), n).is_err() ||
                    m.memory().write_bytes(static_cast<GuestAddr>(dbits + db + dp * r), row.data(), n).is_err())
                    hr = kEPointer;
            }
        }
        if (stage != 0) {
            const u64 args[1] = {dest};
            (void)m_rt.call(m, dest, 4, args, 1);
        }
    }
    m_rt.task_free(stage);
    const u32 lh = leave(m, Nest::Lock2D);
    return failed(hr) ? hr : lh;
}

u32 MfObjectBuffer::lock2d_size(Marshaler& m, GuestAddr scan0, GuestAddr pitch, GuestAddr start, GuestAddr length) {
    // Recorded: "Lock2DSize(0) -> 00000000" (the flags are not checked).
    if (scan0 == 0 || pitch == 0 || start == 0 || length == 0) return kEPointer;
    if (const u32 hr = enter(m, Nest::Lock2D, true); failed(hr)) return hr;
    const u32 ap = static_cast<u32>(m_pitch < 0 ? -m_pitch : m_pitch);
    (void)m.write_ptr(scan0, m_bits);
    (void)m.write_u32(pitch, static_cast<u32>(m_pitch));
    (void)m.write_ptr(start, m_bits);  // recorded "start=scanline0"
    (void)m.write_u32(length, ap * m_lock2d_rows);  // recorded "NV12 176x144 pitch=256 length=55296"
    return kSOk;
}

u32 MfObjectBuffer::get_service(Marshaler& m, GuestAddr service, GuestAddr riid, GuestAddr out) {
    if (out == 0 || service == 0 || riid == 0) return kEPointer;
    (void)m.write_ptr(out, 0);
    MfGuid g{};
    if (!MfAttributeStore::read_guid(m, service, g)) return kEPointer;
    if (g != mft::MR_BUFFER_SERVICE) return kMfEUnsupportedService;
    // Recorded "GetService(MR_BUFFER_SERVICE, IDirect3DSurface9 / IWICBitmap) -> 00000000 same".
    return m_rt.query(m, m_object, riid, out);
}

u64 MfObjectBuffer::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface == MfIface::GetService) {
        if (slot != 3) return kENotImpl;
        return get_service(m, m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3));
    }
    if (iface == MfIface::Buffer2D || iface == MfIface::Buffer2D2) {
        switch (slot) {
            case 3: {  // Lock2D(BYTE** pbScanline0, LONG* plPitch)
                const GuestAddr ps = m.arg_ptr(1), pp = m.arg_ptr(2);
                if (ps == 0 || pp == 0) return kEPointer;
                if (const u32 hr = enter(m, Nest::Lock2D, true); failed(hr)) return hr;
                (void)m.write_ptr(ps, m_bits);
                (void)m.write_u32(pp, static_cast<u32>(m_pitch));
                return kSOk;
            }
            case 4: return leave(m, Nest::Lock2D);
            case 5: {  // GetScanline0AndPitch(BYTE**, LONG*)
                std::lock_guard<std::recursive_mutex> lock(m_mu);
                if (m_nest != Nest::Lock2D) return kHrWasUnlocked;  // recorded "unlocked -> 800702cb"
                const GuestAddr ps = m.arg_ptr(1), pp = m.arg_ptr(2);
                if (ps == 0 || pp == 0) return kEPointer;
                (void)m.write_ptr(ps, m_bits);
                (void)m.write_u32(pp, static_cast<u32>(m_pitch));
                return kSOk;
            }
            case 6:  // IsContiguousFormat(BOOL*): recorded FALSE
                return m.write_u32(m.arg_ptr(1), 0).is_ok() ? kSOk : kEPointer;
            case 7:  // GetContiguousLength(DWORD*)
                return m.write_u32(m.arg_ptr(1), m_max).is_ok() ? kSOk : kEPointer;
            case 8: return contiguous_copy(m, m.arg_ptr(1), m.arg32(2), true);
            case 9: return contiguous_copy(m, m.arg_ptr(1), m.arg32(2), false);
            case 10:  // Lock2DSize(MF2DBuffer_LockFlags, BYTE**, LONG*, BYTE**, DWORD*)
                if (iface != MfIface::Buffer2D2) return kENotImpl;
                return lock2d_size(m, m.arg_ptr(2), m.arg_ptr(3), m.arg_ptr(4), m.arg_ptr(5));
            case 11:  // Copy2DTo(IMF2DBuffer2*)
                if (iface != MfIface::Buffer2D2) return kENotImpl;
                return copy2d_to(m, m.arg_ptr(1));
            default: return kENotImpl;
        }
    }
    return MfBufferObject::call(iface, slot, m);
}

// ---------------------------------------------------------------------------
// Factories
// ---------------------------------------------------------------------------

u32 mf_create_dx_surface_buffer(MfRuntime& rt, Marshaler& m, GuestAddr riid, GuestAddr surface, bool bottom_up,
                                GuestAddr out) {
    MfGuid iid{};
    if (riid == 0 || !MfAttributeStore::read_guid(m, riid, iid)) {
        (void)m.raise_access_violation(false, riid);
        return kEPointer;
    }
    if (out == 0) return kEPointer;
    (void)m.write_ptr(out, 0);
    if (iid != kIID_IDirect3DSurface9) return kEInvalidArg;  // recorded "riid=IUnknown -> 80070057"
    if (surface == 0) {
        (void)m.raise_access_violation(false, 0);  // recorded "(IDirect3DSurface9, NULL): exception c0000005"
        return kEPointer;
    }
    GuestAddr s9 = 0;
    // Recorded "a non-surface -> 80004002 null", "a texture (not a surface) -> 80004002".
    if (const u32 hr = query_iid(rt, m, surface, kIID_IDirect3DSurface9, s9); failed(hr)) return hr;
    // GetDesc(D3DSURFACE_DESC*): {Format, Type, Usage, Pool, MultiSampleType,
    // MultiSampleQuality, Width, Height}, eight 32-bit fields.
    const GuestAddr d = rt.task_alloc(32);
    if (d == 0) {
        rt.release(m, s9);
        return kEOutOfMemory;
    }
    for (u32 i = 0; i < 32; i += 8) (void)m.write_u64(d + i, 0);
    const u64 args[2] = {s9, d};
    u32 hr = rt.call(m, s9, kSurfaceGetDesc, args, 2);
    const u32 format = m.read_u32(d).value_or(0), w = m.read_u32(d + 24).value_or(0), h = m.read_u32(d + 28).value_or(0);
    rt.task_free(d);
    if (failed(hr)) {
        rt.release(m, s9);
        return hr;
    }
    auto layout = d3d9_layout(format, w, h);
    if (!layout) {
        unimplemented_once("MFCreateDXSurfaceBuffer: a surface format without a recorded layout");
        rt.release(m, s9);
        return kMfEInvalidMediaType;
    }
    if (bottom_up && layout->planar) {
        rt.release(m, s9);
        return kMfEInvalidMediaType;  // recorded "NV12 / YV12 / P010 bottomup=1 create -> c00d36b4"
    }
    auto b = std::make_shared<MfD3D9ObjectBuffer>(rt, s9, std::move(layout->planes), layout->lock2d_rows, bottom_up);
    const GuestAddr cell = rt.table.create(m, b, MfIface::MediaBuffer);
    if (cell == 0) {
        rt.release(m, s9);
        return kEOutOfMemory;
    }
    (void)m.write_ptr(out, cell);
    return kSOk;
}

u32 mf_create_wic_bitmap_buffer(MfRuntime& rt, Marshaler& m, GuestAddr riid, GuestAddr bitmap, GuestAddr out) {
    (void)riid;  // recorded: not checked ("riid=IUnknown -> 00000000")
    if (out == 0) return kEPointer;
    (void)m.write_ptr(out, 0);
    if (bitmap == 0) {
        (void)m.raise_access_violation(false, 0);  // recorded "(IWICBitmap, NULL): exception c0000005"
        return kEPointer;
    }
    GuestAddr bmp = 0;
    if (const u32 hr = query_iid(rt, m, bitmap, kIidIWICBitmap, bmp); failed(hr)) return hr;  // "a non-bitmap -> 80004002"
    const GuestAddr st = rt.task_alloc(24);
    if (st == 0) {
        rt.release(m, bmp);
        return kEOutOfMemory;
    }
    (void)m.write_u64(st, 0);
    (void)m.write_u64(st + 8, 0);
    (void)m.write_u64(st + 16, 0);
    const u64 sa[3] = {bmp, st, st + 4};
    u32 hr = rt.call(m, bmp, kWicGetSize, sa, 3);
    MfGuid pf{};
    if (!failed(hr)) {
        const u64 fa[2] = {bmp, st + 8};
        hr = rt.call(m, bmp, kWicGetPixelFormat, fa, 2);
        if (!failed(hr) && !MfAttributeStore::read_guid(m, st + 8, pf)) hr = kEPointer;
    }
    const u32 w = m.read_u32(st).value_or(0), h = m.read_u32(st + 4).value_or(0);
    rt.task_free(st);
    const u32 bpp = failed(hr) ? 0 : wic_bpp(pf);
    if (failed(hr) || bpp == 0) {
        rt.release(m, bmp);
        return failed(hr) ? hr : kEInvalidArg;  // recorded "24bppBGR ... create -> 80070057" and the sweep
    }
    Layout l = packed(bpp, w, h);
    auto b = std::make_shared<MfWicObjectBuffer>(rt, bmp, std::move(l.planes), l.lock2d_rows, w, h);
    const GuestAddr cell = rt.table.create(m, b, MfIface::MediaBuffer);
    if (cell == 0) {
        rt.release(m, bmp);
        return kEOutOfMemory;
    }
    (void)m.write_ptr(out, cell);
    return kSOk;
}

}  // namespace vitreo::winapi::mfplat
