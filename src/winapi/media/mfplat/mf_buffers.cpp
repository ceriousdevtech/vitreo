// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"

#include <algorithm>
#include <bit>
#include <vector>

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 MF_E_INVALIDMEDIATYPE_2D_HR = 0xC00D36B4u;  // MF_E_INVALIDMEDIATYPE

// IMFMediaBuffer slots (mf_vtable_table.inc).
constexpr u32 kLock = 3, kUnlock = 4, kGetCurrentLength = 5, kSetCurrentLength = 6,
              kGetMaxLength = 7;

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

/// IMF2DBuffer / IMF2DBuffer2 (mfobjects.h).
const MfGuid& iid_2d() { return MfObjectTable::iid(MfIface::Buffer2D); }
const MfGuid& iid_2d2() { return MfObjectTable::iid(MfIface::Buffer2D2); }

} // namespace

// ---------------------------------------------------------------------------
// IMFMediaBuffer
// ---------------------------------------------------------------------------

std::optional<MfIface> MfBufferObject::query(const MfGuid& iid) const {
    // Recorded: a memory buffer answers only IUnknown and IMFMediaBuffer
    // (IMF2DBuffer, IMF2DBuffer2, IMFDXGIBuffer, IMFAttributes refused).
    if (iid == MfObjectTable::iid(MfIface::MediaBuffer)) return MfIface::MediaBuffer;
    return std::nullopt;
}

u32 MfBufferObject::lock(Marshaler& m, GuestAddr& data) {
    (void)m;
    m_locks.fetch_add(1);
    data = m_data;
    return S_OK_HR;
}

u32 MfBufferObject::unlock(Marshaler& m) {
    (void)m;
    u32 cur = m_locks.load();
    while (cur != 0 && !m_locks.compare_exchange_weak(cur, cur - 1)) {
    }
    return S_OK_HR;
}

u32 MfBufferObject::set_current_length(u32 n) {
    if (n > m_max) return E_INVALIDARG_HR;
    m_cur.store(n);
    return S_OK_HR;
}

u64 MfBufferObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    switch (slot) {
        case kLock: { // Lock(BYTE** ppbBuffer, DWORD* pcbMaxLength, DWORD* pcbCurrentLength)
            const GuestAddr pp = m.arg_ptr(1);
            if (pp == 0) return E_POINTER_HR;  // recorded "Lock(NULL, ..) -> 80004003"
            GuestAddr data = 0;
            if (const u32 hr = lock(m, data); failed(hr)) return hr;
            if (m.write_ptr(pp, data).is_err()) {
                (void)unlock(m);
                return E_POINTER_HR;
            }
            if (const GuestAddr pmax = m.arg_ptr(2); pmax != 0) (void)m.write_u32(pmax, lock_max_length());
            if (const GuestAddr pcur = m.arg_ptr(3); pcur != 0) (void)m.write_u32(pcur, current_length());
            return S_OK_HR;
        }
        case kUnlock:
            return unlock(m);
        case kGetCurrentLength:
            return m.write_u32(m.arg_ptr(1), current_length()).is_ok() ? S_OK_HR : E_POINTER_HR;
        case kSetCurrentLength:
            return set_current_length(m.arg32(1));
        case kGetMaxLength:
            return m.write_u32(m.arg_ptr(1), max_length()).is_ok() ? S_OK_HR : E_POINTER_HR;
        default:
            return E_NOTIMPL_HR;
    }
}

void MfMemoryBuffer::on_final_release(Marshaler& m) {
    (void)m;
    if (m_data != 0 && m_rt.services.heap_free) m_rt.services.heap_free(m_data);
    m_data = 0;
}

// ---------------------------------------------------------------------------
// Wrapper
// ---------------------------------------------------------------------------

MfWrapperBuffer::MfWrapperBuffer(MfRuntime& rt, GuestAddr parent, u32 offset, u32 length)
    : MfBufferObject(rt), m_parent(parent), m_offset(offset) {
    m_max = length;
    m_cur = length;  // recorded: GetCurrentLength = length
}

u32 MfWrapperBuffer::lock(Marshaler& m, GuestAddr& data) {
    MfBuffers access(m_rt);
    GuestAddr parent_data = 0;
    if (const u32 hr = access.lock_any(m, m_parent, parent_data, nullptr, nullptr); failed(hr)) {
        return hr;
    }
    m_locks.fetch_add(1);
    data = parent_data + m_offset;  // recorded "at=parent+10"
    return S_OK_HR;
}

u32 MfWrapperBuffer::unlock(Marshaler& m) {
    u32 cur = m_locks.load();
    while (cur != 0) {
        if (m_locks.compare_exchange_weak(cur, cur - 1)) {
            MfBuffers access(m_rt);
            (void)access.unlock_any(m, m_parent);
            break;
        }
    }
    return S_OK_HR;
}

void MfWrapperBuffer::on_final_release(Marshaler& m) {
    // Balance locks the caller left (Unlock was never called), then drop
    // the parent reference taken at creation.
    MfBuffers access(m_rt);
    for (u32 n = m_locks.exchange(0); n != 0; --n) (void)access.unlock_any(m, m_parent);
    (void)m_rt.release(m, m_parent);
}

// ---------------------------------------------------------------------------
// IMediaBuffer (mediaobj.h)
// ---------------------------------------------------------------------------

std::optional<MfIface> MfLegacyBuffer::query(const MfGuid& iid) const {
    if (iid == MfObjectTable::iid(MfIface::LegacyMediaBuffer)) return MfIface::LegacyMediaBuffer;
    return std::nullopt;  // recorded: IMFMediaBuffer refused
}

std::optional<u32> MfLegacyBuffer::query_forward(Marshaler& m, const MfGuid& iid, GuestAddr riid,
                                                 GuestAddr out) {
    // Learn: the DMO buffer "also exposes the IMFSample interface" and calls
    // through to pSample (recorded "IMediaBuffer QI IMFSample -> same"); no
    // sample: E_NOINTERFACE (recorded). It exposes IMF2DBuffer when the MF
    // buffer does (Learn), by the MF buffer's own interface.
    if (iid == MfObjectTable::iid(MfIface::Sample)) {
        if (m_sample == 0) {
            (void)m.write_ptr(out, 0);
            return E_NOINTERFACE_HR;
        }
        return m_rt.query(m, m_sample, riid, out);
    }
    if (iid == iid_2d() || iid == iid_2d2()) return m_rt.query(m, m_buffer, riid, out);
    return std::nullopt;
}

u64 MfLegacyBuffer::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    MfBuffers access(m_rt);
    switch (slot) {
        case 3: { // SetLength(DWORD cbLength): MF current length = offset + cbLength
            u32 max = 0;
            if (const u32 hr = access.max_length_any(m, m_buffer, max); failed(hr)) return hr;
            const u32 n = m.arg32(1);
            if (n > max - m_offset) return E_INVALIDARG_HR;  // recorded SetLength(91) of 90
            const u32 hr = access.set_current_length_any(m, m_buffer, m_offset + n);
            if (!failed(hr)) {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_length = n;
            }
            return hr;
        }
        case 4: { // GetMaxLength(DWORD*)
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_POINTER_HR;
            u32 max = 0;
            if (const u32 hr = access.max_length_any(m, m_buffer, max); failed(hr)) return hr;
            return m.write_u32(p, max - m_offset).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 5: { // GetBufferAndLength(BYTE**, DWORD*): at least one non-NULL (Learn)
            const GuestAddr pp = m.arg_ptr(1);
            const GuestAddr plen = m.arg_ptr(2);
            if (pp == 0 && plen == 0) return E_POINTER_HR;
            if (pp != 0) {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_locked) {
                    // The pointer stays valid for the DMO buffer's life: the
                    // MF buffer is locked once and unlocked at final release.
                    if (const u32 hr = access.lock_any(m, m_buffer, m_data, nullptr, nullptr);
                        failed(hr)) {
                        return hr;
                    }
                    m_locked = true;
                }
                if (m.write_ptr(pp, m_data + m_offset).is_err()) return E_POINTER_HR;
            }
            if (plen != 0) {
                // Recorded (mf_m1_addenda_probe): the length SetLength last
                // set ("cur 10 ... length=5"); before any, the MF current
                // length less the offset as a DWORD, which wraps for an
                // offset past it ("offset 61 cur 60 ... length=4294967295").
                std::optional<u32> set;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    set = m_length;
                }
                u32 len = 0;
                if (set) {
                    len = *set;
                } else {
                    u32 cur = 0;
                    if (const u32 hr = access.current_length_any(m, m_buffer, cur); failed(hr)) return hr;
                    len = cur - m_offset;
                }
                if (m.write_u32(plen, len).is_err()) return E_POINTER_HR;
            }
            return S_OK_HR;
        }
        default:
            return E_NOTIMPL_HR;
    }
}

void MfLegacyBuffer::on_final_release(Marshaler& m) {
    MfBuffers access(m_rt);
    if (m_locked) (void)access.unlock_any(m, m_buffer);
    m_locked = false;
    (void)m_rt.release(m, m_buffer);
    (void)m_rt.release(m, m_sample);
}

// ---------------------------------------------------------------------------
// Factories
// ---------------------------------------------------------------------------

std::shared_ptr<MfMemoryBuffer> MfBuffers::new_memory(Marshaler& m, u32 max, u32 align) {
    if (align < kDefaultAlign) align = kDefaultAlign;
    // A 32-bit guest cannot address an allocation whose aligned size does
    // not fit its address space (recorded x86 MFCreateMemoryBuffer
    // (0xFFFFFFFF) -> E_OUTOFMEMORY; x64 succeeds).
    if (!m.cpu_is_64bit() && static_cast<u64>(max) + align - 1 > 0xFFFFFFFFull) return nullptr;
    if (!m_rt.services.heap_alloc) return nullptr;
    const GuestAddr data = m_rt.services.heap_alloc(max == 0 ? 1u : max, align);
    if (data == 0) return nullptr;
    return std::make_shared<MfMemoryBuffer>(m_rt, data, max);
}

namespace {
u32 publish(MfRuntime& rt, Marshaler& m, std::shared_ptr<MfObject> obj, MfIface iface, GuestAddr out) {
    const GuestAddr cell = rt.table.create(m, obj, iface);
    if (cell == 0) {
        obj->on_final_release(m);
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.table.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}
} // namespace

GuestAddr MfBuffers::heap_alloc(Marshaler& m, u64 size, u32 flags) {
    constexpr u32 HEAP_ZERO_MEMORY = 0x00000008u;  // winnt.h
    const bool is64 = m.cpu_is_64bit();
    const u32 align = is64 ? 16u : 8u;            // MEMORY_ALLOCATION_ALIGNMENT
    // Beyond the guest address space (recorded SIZE_MAX -> NULL).
    if (size > (is64 ? (u64{1} << 47) : u64{0x7FFFFFFF})) return 0;
    if (!m_rt.services.heap_alloc) return 0;
    const u64 bytes = size == 0 ? 1 : size;
    const GuestAddr p = m_rt.services.heap_alloc(bytes, align);
    if (p == 0) return 0;
    if (flags & HEAP_ZERO_MEMORY) {
        std::vector<u8> zero(static_cast<usize>(std::min<u64>(bytes, 1u << 20)), 0);
        for (u64 off = 0; off < bytes; off += zero.size()) {
            const u64 n = std::min<u64>(zero.size(), bytes - off);
            if (m.memory().write_bytes(p + off, zero.data(), static_cast<usize>(n)).is_err()) break;
        }
    }
    return p;
}

void MfBuffers::heap_free(GuestAddr p) {
    if (p != 0 && m_rt.services.heap_free) m_rt.services.heap_free(p);
}

u32 MfBuffers::create_memory(Marshaler& m, u32 max, GuestAddr out) {
    return create_aligned(m, max, kDefaultAlign - 1, out);
}

u32 MfBuffers::create_aligned(Marshaler& m, u32 max, u32 align_mask, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;  // recorded "MFCreateMemoryBuffer(16, NULL) -> 80004003"
    // MF_n_BYTE_ALIGNMENT is n-1; a value that is not a mask (recorded 5 ->
    // S_OK) gets the smallest power of two that clears its bits.
    const u32 align = static_cast<u32>(std::bit_ceil(static_cast<u64>(align_mask) + 1));
    auto buf = new_memory(m, max, align);
    if (!buf) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    return publish(m_rt, m, std::move(buf), MfIface::MediaBuffer, out);
}

u32 MfBuffers::create_wrapper(Marshaler& m, GuestAddr parent, u32 offset, u32 length,
                              GuestAddr out) {
    if (parent == 0) {
        // Recorded: "MFCreateMediaBufferWrapper(NULL buffer): exception c0000005".
        (void)m.raise_access_violation(false, 0);
        return E_POINTER_HR;
    }
    if (out == 0) return E_POINTER_HR;
    // Recorded: offset + length past the parent's maximum still succeeds
    // (Learn's E_INVALIDARG rule is not applied by Windows).
    m_rt.add_ref(m, parent);
    auto w = std::make_shared<MfWrapperBuffer>(m_rt, parent, offset, length);
    return publish(m_rt, m, std::move(w), MfIface::MediaBuffer, out);
}

u32 MfBuffers::create_legacy(Marshaler& m, GuestAddr sample, GuestAddr buffer, u32 offset,
                             GuestAddr out) {
    if (buffer == 0) {
        // Recorded: "...(NULL buffer): exception c0000005".
        (void)m.raise_access_violation(false, 0);
        return E_INVALIDARG_HR;
    }
    if (out == 0) return E_POINTER_HR;
    u32 max = 0;
    if (const u32 hr = max_length_any(m, buffer, max); failed(hr)) return hr;
    if (offset > max) return E_INVALIDARG_HR;  // recorded offset 101 of 100
    m_rt.add_ref(m, buffer);
    m_rt.add_ref(m, sample);
    auto lb = std::make_shared<MfLegacyBuffer>(m_rt, sample, buffer, offset);
    return publish(m_rt, m, std::move(lb), MfIface::LegacyMediaBuffer, out);
}


// ---------------------------------------------------------------------------
// 2D buffer
// ---------------------------------------------------------------------------

namespace {
constexpr u32 MF_E_INVALIDREQUEST_HR = 0xC00D36B2u;
constexpr u32 MF_E_UNEXPECTED_HR = 0xC00D36BBu;
constexpr u32 ERROR_WAS_UNLOCKED_HR = 0x800702CBu;  // HRESULT_FROM_WIN32(ERROR_WAS_UNLOCKED)
constexpr u32 ARITHMETIC_OVERFLOW_HR = 0x80070216u; // HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW)
constexpr u32 FALSE_V = 0;

/// Visit the contiguous form: (surface address, contiguous offset, bytes)
/// for every row of every plane, stopping at the contiguous length.
template <class F>
bool for_each_row(const Mf2DGeometry& g, GuestAddr base, F&& f) {
    u32 done = 0;
    for (const MfPlane& p : g.planes) {
        for (u32 r = 0; r < p.rows && done < g.contiguous_length; ++r) {
            const u32 n = std::min(p.row_bytes, g.contiguous_length - done);
            const u64 at = static_cast<u64>(p.offset) + static_cast<u64>(r) * p.pitch;
            if (at + n > g.max_length) return false;
            if (!f(base + at, done, n)) return false;
            done += n;
        }
    }
    return true;
}
} // namespace

MfBuffer2D::MfBuffer2D(MfRuntime& rt, GuestAddr data, Mf2DGeometry g, u32 width, u32 height)
    : MfBufferObject(rt), m_g(std::move(g)), m_width(width), m_height(height) {
    m_data = data;
    m_max = m_g.max_length;
}

std::optional<MfIface> MfBuffer2D::query(const MfGuid& iid) const {
    // Recorded: IMF2DBuffer2 answered, IMFDXGIBuffer / IMFAttributes refused.
    if (iid == MfObjectTable::iid(MfIface::MediaBuffer)) return MfIface::MediaBuffer;
    if (iid == iid_2d() || iid == iid_2d2()) return MfIface::Buffer2D2;
    return std::nullopt;
}

bool MfBuffer2D::to_contiguous(Marshaler& m, GuestAddr dst) const {
    std::vector<u8> row;
    return for_each_row(m_g, m_data, [&](GuestAddr at, u32 off, u32 n) {
        row.resize(n);
        return m.memory().read_bytes(at, row.data(), n).is_ok() &&
               m.memory().write_bytes(dst + off, row.data(), n).is_ok();
    });
}

bool MfBuffer2D::from_contiguous(Marshaler& m, GuestAddr src) const {
    std::vector<u8> row;
    return for_each_row(m_g, m_data, [&](GuestAddr at, u32 off, u32 n) {
        row.resize(n);
        return m.memory().read_bytes(src + off, row.data(), n).is_ok() &&
               m.memory().write_bytes(at, row.data(), n).is_ok();
    });
}

u32 MfBuffer2D::lock(Marshaler& m, GuestAddr& data) {
    std::lock_guard<std::mutex> lock(m_state);
    if (m_lock2d != 0) return MF_E_INVALIDREQUEST_HR;  // recorded "Lock while Lock2D held"
    // Recorded (mf_m1_addenda_probe "huge RGB32 65536x65536"): a surface
    // whose contiguous form does not fit 32 bits cannot be locked flat.
    if (m_g.contiguous_overflow) return ARITHMETIC_OVERFLOW_HR;
    if (m_locks.load() == 0) {
        if (m_shadow == 0) {
            if (!m_rt.services.heap_alloc) return E_OUTOFMEMORY_HR;
            m_shadow = m_rt.services.heap_alloc(m_g.contiguous_length == 0 ? 1u : m_g.contiguous_length,
                                                MfBuffers::kDefaultAlign);
            if (m_shadow == 0) return E_OUTOFMEMORY_HR;
        }
        if (!to_contiguous(m, m_shadow)) return E_POINTER_HR;
    }
    m_locks.fetch_add(1);
    m_cur.store(m_g.contiguous_length);  // recorded "GetCurrentLength after Lock/Unlock"
    data = m_shadow;
    return S_OK_HR;
}

u32 MfBuffer2D::unlock(Marshaler& m) {
    std::lock_guard<std::mutex> lock(m_state);
    const u32 n = m_locks.load();
    if (n == 0) return S_OK_HR;  // Unlock never fails (recorded for 1D)
    m_locks.store(n - 1);
    if (n == 1) (void)from_contiguous(m, m_shadow);  // recorded wb=
    return S_OK_HR;
}

void MfBuffer2D::on_final_release(Marshaler& m) {
    (void)m;
    if (m_rt.services.heap_free) {
        if (m_data != 0) m_rt.services.heap_free(m_data);
        if (m_shadow != 0) m_rt.services.heap_free(m_shadow);
    }
    m_data = m_shadow = 0;
}

u32 MfBuffer2D::lock2d(Marshaler& m, GuestAddr pscan0, GuestAddr ppitch) {
    std::lock_guard<std::mutex> lock(m_state);
    if (m_locks.load() != 0) return MF_E_UNEXPECTED_HR;  // recorded "Lock2D while Lock held"
    if (pscan0 == 0 || ppitch == 0) return E_POINTER_HR;
    if (m.write_ptr(pscan0, m_data + m_g.scan0_offset).is_err() ||
        m.write_u32(ppitch, static_cast<u32>(m_g.pitch)).is_err()) {
        return E_POINTER_HR;
    }
    ++m_lock2d;
    m_cur.store(m_g.contiguous_length);
    return S_OK_HR;
}

u64 MfBuffer2D::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface != MfIface::Buffer2D2 && iface != MfIface::Buffer2D) return MfBufferObject::call(iface, slot, m);
    switch (slot) {
        case 3: // Lock2D(BYTE** ppbScanline0, LONG* plPitch)
            return lock2d(m, m.arg_ptr(1), m.arg_ptr(2));
        case 4: { // Unlock2D
            std::lock_guard<std::mutex> lock(m_state);
            if (m_lock2d == 0) return ERROR_WAS_UNLOCKED_HR;  // recorded "Unlock2D unbalanced"
            --m_lock2d;
            return S_OK_HR;
        }
        case 5: { // GetScanline0AndPitch(BYTE**, LONG*)
            const GuestAddr ps = m.arg_ptr(1);
            const GuestAddr pp = m.arg_ptr(2);
            std::lock_guard<std::mutex> lock(m_state);
            if (m_lock2d == 0) {
                if (ps != 0) (void)m.write_ptr(ps, 0);  // recorded "unlocked -> 800702cb null"
                return ERROR_WAS_UNLOCKED_HR;
            }
            if (ps == 0 || pp == 0) return E_POINTER_HR;
            (void)m.write_ptr(ps, m_data + m_g.scan0_offset);
            (void)m.write_u32(pp, static_cast<u32>(m_g.pitch));
            return S_OK_HR;
        }
        case 6: // IsContiguousFormat(BOOL*): recorded FALSE for every grid row
            return m.write_u32(m.arg_ptr(1), FALSE_V).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 7: // GetContiguousLength(DWORD*)
            return m.write_u32(m.arg_ptr(1), m_g.contiguous_length).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 8: { // ContiguousCopyTo(BYTE*, DWORD)
            if (m.arg32(2) < m_g.contiguous_length) return E_INVALIDARG_HR;  // recorded "short"
            std::lock_guard<std::mutex> lock(m_state);
            return to_contiguous(m, m.arg_ptr(1)) ? S_OK_HR : E_POINTER_HR;
        }
        case 9: { // ContiguousCopyFrom(const BYTE*, DWORD)
            if (m.arg32(2) < m_g.contiguous_length) return E_INVALIDARG_HR;
            std::lock_guard<std::mutex> lock(m_state);
            if (!from_contiguous(m, m.arg_ptr(1))) return E_POINTER_HR;
            m_cur.store(m_g.contiguous_length);  // recorded 38016
            return S_OK_HR;
        }
        case 10: { // Lock2DSize(flags, BYTE** scan0, LONG* pitch, BYTE** start, DWORD* len)
            (void)m.arg32(1);  // recorded: every flag value (0, 0x10 too) succeeds alike
            const GuestAddr pstart = m.arg_ptr(4);
            const GuestAddr plen = m.arg_ptr(5);
            if (pstart == 0 || plen == 0) return E_POINTER_HR;
            if (const u32 hr = lock2d(m, m.arg_ptr(2), m.arg_ptr(3)); failed(hr)) return hr;
            (void)m.write_ptr(pstart, m_data);  // recorded start=scan0 (top-down)
            (void)m.write_u32(plen, m_g.max_length);  // recorded len=41472 (max)
            return S_OK_HR;
        }
        case 11: { // Copy2DTo(IMF2DBuffer2* pDestBuffer)
            const GuestAddr dst = m.arg_ptr(1);
            if (dst == 0) return E_INVALIDARG_HR;  // recorded "Copy2DTo NULL -> 80070057"
            auto target = m_rt.table.find_as<MfBuffer2D>(dst);
            if (!target) {
                // A guest IMF2DBuffer2: copy through its Lock2D/Unlock2D.
                const GuestAddr stage = m_rt.task_alloc(16);
                if (stage == 0) return E_OUTOFMEMORY_HR;
                const u64 args[3] = {dst, stage, stage + 8};
                u32 hr = m_rt.call(m, dst, 3, args, 3);
                if (!failed(hr)) {
                    const GuestAddr s0 = static_cast<GuestAddr>(m.read_ptr(stage).value_or(0));
                    const i32 pitch = static_cast<i32>(m.read_u32(stage + 8).value_or(0));
                    std::vector<u8> row;
                    std::lock_guard<std::mutex> lock(m_state);
                    for (u32 r = 0; r < m_height; ++r) {
                        const MfPlane& y = m_g.planes[0];
                        row.resize(y.row_bytes);
                        const GuestAddr from = m_data + m_g.scan0_offset + static_cast<i64>(m_g.pitch) * r;
                        if (m.memory().read_bytes(from, row.data(), row.size()).is_err() ||
                            m.memory().write_bytes(s0 + static_cast<i64>(pitch) * r, row.data(), row.size()).is_err()) {
                            hr = E_POINTER_HR;
                            break;
                        }
                    }
                    const u64 uargs[1] = {dst};
                    (void)m_rt.call(m, dst, 4, uargs, 1);
                }
                m_rt.task_free(stage);
                return hr;
            }
            if (target.get() == this) return S_OK_HR;
            // Same format: plane by plane, the overlapping rows and bytes
            // (recorded: a larger destination succeeds).
            const Mf2DGeometry& dg = target->geometry();
            std::vector<u8> row;
            std::scoped_lock both(m_state, target->m_state);
            for (usize p = 0; p < m_g.planes.size() && p < dg.planes.size(); ++p) {
                const MfPlane& a = m_g.planes[p];
                const MfPlane& b = dg.planes[p];
                const u32 rows = std::min(a.rows, b.rows);
                const u32 n = std::min(a.row_bytes, b.row_bytes);
                row.resize(n);
                for (u32 r = 0; r < rows; ++r) {
                    if (m.memory().read_bytes(m_data + a.offset + static_cast<u64>(r) * a.pitch, row.data(), n).is_err() ||
                        m.memory().write_bytes(target->m_data + b.offset + static_cast<u64>(r) * b.pitch, row.data(), n).is_err()) {
                        return E_POINTER_HR;
                    }
                }
            }
            return S_OK_HR;
        }
        default:
            return E_NOTIMPL_HR;
    }
}

u32 MfBuffers::create_2d(Marshaler& m, u32 w, u32 h, u32 fourcc, bool bottom_up, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;
    Mf2DResult g = mf_2d_geometry(fourcc, w, h, bottom_up);
    if (failed(g.hr)) {
        (void)m.write_ptr(out, 0);
        return g.hr;
    }
    if (!m.cpu_is_64bit() && static_cast<u64>(g.geometry.max_length) + 63 > 0xFFFFFFFFull) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    const GuestAddr data = m_rt.services.heap_alloc
                               ? m_rt.services.heap_alloc(std::max(g.geometry.max_length, 1u), 64)
                               : 0;
    if (data == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    auto b = std::make_shared<MfBuffer2D>(m_rt, data, std::move(g.geometry), w, h);
    return publish(m_rt, m, std::move(b), MfIface::MediaBuffer, out);
}

u32 MfBuffers::create_from_media_type(Marshaler& m, GuestAddr type, i64 duration, u32 min_length,
                                      u32 min_alignment, GuestAddr out) {
    using namespace mfguid;
    constexpr u32 MF_E_ATTRIBUTENOTFOUND_HR = 0xC00D36E6u;
    constexpr u32 MF_E_DURATION_TOO_LONG_HR = 0xC00D3707u;
    if (type == 0) return E_INVALIDARG_HR;  // recorded "MFCreateMediaBufferFromMediaType(NULL type)"
    u32 hr = S_OK_HR;
    auto items = MfAttributeStore::read_any(m_rt, m, type, hr);
    if (!items) return hr;
    const auto major = mfconv::get_guid(*items, MF_MT_MAJOR_TYPE);
    if (!major) return MF_E_ATTRIBUTENOTFOUND_HR;  // recorded "type with no major"
    // Recorded: buffers are 16-byte aligned at least; a larger
    // dwMinAlignment mask raises it.
    const u32 align_mask = std::max<u32>(min_alignment, 15);
    if (*major == MFMediaType_Audio) {
        if (duration < 0) return E_INVALIDARG_HR;                       // recorded "dur=-1"
        if (duration > 36000000000ll) return MF_E_DURATION_TOO_LONG_HR; // recorded, bisected: one hour
        const u32 block = mfconv::get_u32(*items, MF_MT_AUDIO_BLOCK_ALIGNMENT).value_or(0);
        const u32 avg = mfconv::get_u32(*items, MF_MT_AUDIO_AVG_BYTES_PER_SECOND).value_or(0);
        // Recorded (every row of the audio grid, both bitnesses): the
        // duration's bytes are (avg * duration) / 10^7 in wrapping signed
        // 64-bit arithmetic, kept as a DWORD; with A = max(dwMinAlignment,
        // 16) the size is ((bytes / A) + 1) * A + 1 rounded up to the block
        // alignment (all DWORD arithmetic), 0 without a block alignment, and
        // never below dwMinLength.
        const u64 product = static_cast<u64>(avg) * static_cast<u64>(duration);
        const u32 bytes = static_cast<u32>(static_cast<i64>(product) / 10000000ll);
        const u32 a = std::max<u32>(min_alignment, 16);
        u32 size = 0;
        if (block != 0) {
            const u32 g = (bytes / a + 1) * a + 1;
            size = (g + block - 1) / block * block;
        }
        return create_aligned(m, std::max(size, min_length), align_mask, out);
    }
    if (*major == MFMediaType_Video) {
        const auto sub = mfconv::get_guid(*items, MF_MT_SUBTYPE);
        const auto frame = mfconv::get_u64(*items, MF_MT_FRAME_SIZE);
        if (!sub || !frame) {
            // Recorded: a minimum length makes a plain buffer of it.
            if (min_length != 0) return create_aligned(m, min_length, align_mask, out);
            return MF_E_ATTRIBUTENOTFOUND_HR;
        }
        const u32 w = static_cast<u32>(*frame >> 32), h = static_cast<u32>(*frame);
        if (!is_base(*sub) || !mf_layout_for_fourcc(sub->data1)) {
            // Recorded: a compressed subtype needs a minimum length.
            if (min_length != 0) return create_aligned(m, min_length, align_mask, out);
            return E_INVALIDARG_HR;
        }
        // Recorded: a negative MF_MT_DEFAULT_STRIDE asks for a bottom-up
        // surface; the duration, minimum length and sample size are ignored.
        const i32 stride = static_cast<i32>(mfconv::get_u32(*items, MF_MT_DEFAULT_STRIDE).value_or(0));
        const u32 created = create_2d(m, w, h, sub->data1, stride < 0, out);
        if (created != MF_E_INVALIDMEDIATYPE_2D_HR) return created;
        // Recorded: a planar format refuses bottom-up; the buffer is then
        // flat, sized as an image whose width is the stride's pixel count.
        const auto layout = mf_layout_for_fourcc(sub->data1);
        const u32 abs_stride = static_cast<u32>(stride < 0 ? -static_cast<i64>(stride) : stride);
        u32 flat = 0;
        (void)mf_calculate_image_size(true, sub->data1, abs_stride / (layout ? layout->bytes_per_sample : 1u), h, &flat);
        return create_aligned(m, flat, align_mask, out);
    }
    // Recorded: any other major type is a plain buffer of dwMinLength, which
    // must not be zero, aligned as dwMinAlignment asks (the x86 rows show
    // the heap's 8-byte alignment without one: "Binary min=1000 ... align16=0").
    if (min_length == 0) return E_INVALIDARG_HR;
    return create_aligned(m, min_length, min_alignment, out);
}

u32 MfBuffers::copy_image(Marshaler& m, GuestAddr dst, i32 dst_pitch, GuestAddr src, i32 src_pitch,
                          u32 width_bytes, u32 lines) {
    // Learn MFCopyImage: row by row; recorded: negative pitches walk up,
    // zero lines or width leave the destination untouched, a width larger
    // than the destination pitch still copies whole rows.
    std::vector<u8> row(width_bytes);
    for (u32 r = 0; r < lines && width_bytes != 0; ++r) {
        const GuestAddr from = src + static_cast<i64>(src_pitch) * r;
        const GuestAddr to = dst + static_cast<i64>(dst_pitch) * r;
        if (m.memory().read_bytes(from, row.data(), width_bytes).is_err()) {
            (void)m.raise_access_violation(false, from);
            return E_POINTER_HR;
        }
        if (m.memory().write_bytes(to, row.data(), width_bytes).is_err()) {
            (void)m.raise_access_violation(true, to);
            return E_POINTER_HR;
        }
    }
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// Any IMFMediaBuffer
// ---------------------------------------------------------------------------

namespace {
/// Run guest slot @p slot of @p buffer with one [out] DWORD/pointer staged
/// in task memory.
u32 guest_out_call(MfRuntime& rt, Marshaler& m, GuestAddr buffer, u32 slot, u64& value, bool ptr) {
    const GuestAddr stage = rt.task_alloc(8);
    if (stage == 0) return E_OUTOFMEMORY_HR;
    (void)m.write_u64(stage, 0);
    const u64 args[2] = {buffer, stage};
    const u32 hr = rt.call(m, buffer, slot, args, 2);
    value = ptr ? m.read_ptr(stage).value_or(0) : m.read_u32(stage).value_or(0);
    rt.task_free(stage);
    return hr;
}
} // namespace

u32 MfBuffers::lock_any(Marshaler& m, GuestAddr buffer, GuestAddr& data, u32* max, u32* cur) {
    if (auto b = find(buffer)) {
        if (const u32 hr = b->lock(m, data); failed(hr)) return hr;
        if (max) *max = b->max_length();
        if (cur) *cur = b->current_length();
        return S_OK_HR;
    }
    const GuestAddr stage = m_rt.task_alloc(16);
    if (stage == 0) return E_OUTOFMEMORY_HR;
    (void)m.write_u64(stage, 0);
    (void)m.write_u64(stage + 8, 0);
    const u64 args[4] = {buffer, stage, stage + 8, stage + 12};
    const u32 hr = m_rt.call(m, buffer, kLock, args, 4);
    data = static_cast<GuestAddr>(m.read_ptr(stage).value_or(0));
    if (max) *max = m.read_u32(stage + 8).value_or(0);
    if (cur) *cur = m.read_u32(stage + 12).value_or(0);
    m_rt.task_free(stage);
    return hr;
}

u32 MfBuffers::unlock_any(Marshaler& m, GuestAddr buffer) {
    if (auto b = find(buffer)) return b->unlock(m);
    const u64 args[1] = {buffer};
    return m_rt.call(m, buffer, kUnlock, args, 1);
}

u32 MfBuffers::current_length_any(Marshaler& m, GuestAddr buffer, u32& cur) {
    if (auto b = find(buffer)) {
        cur = b->current_length();
        return S_OK_HR;
    }
    u64 v = 0;
    const u32 hr = guest_out_call(m_rt, m, buffer, kGetCurrentLength, v, false);
    cur = static_cast<u32>(v);
    return hr;
}

u32 MfBuffers::max_length_any(Marshaler& m, GuestAddr buffer, u32& max) {
    if (auto b = find(buffer)) {
        max = b->max_length();
        return S_OK_HR;
    }
    u64 v = 0;
    const u32 hr = guest_out_call(m_rt, m, buffer, kGetMaxLength, v, false);
    max = static_cast<u32>(v);
    return hr;
}

u32 MfBuffers::set_current_length_any(Marshaler& m, GuestAddr buffer, u32 cur) {
    if (auto b = find(buffer)) return b->set_current_length(cur);
    const u64 args[2] = {buffer, cur};
    return m_rt.call(m, buffer, kSetCurrentLength, args, 2);
}

} // namespace vitreo::winapi::mfplat
