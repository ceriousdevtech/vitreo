// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_dxgi_buffer.hpp"

#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <vector>

namespace vitreo::winapi::inline mfplat {

using namespace mfdxgi;

namespace {

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

void unimplemented_once(const char* what) {
    static std::mutex mu;
    static std::vector<std::string> said;
    std::lock_guard<std::mutex> lock(mu);
    if (std::find(said.begin(), said.end(), what) != said.end()) return;
    said.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat.dll!MFCreateDXGISurfaceBuffer: %s\n", what);
}

/// Bytes per pixel of a DXGI format's (luma) plane and whether it is the
/// two-plane 4:2:0 layout (Learn DXGI_FORMAT; YUY2 counts one 16-bit
/// element per pixel as D3D11 maps it). 0: no linear layout here.
struct FormatShape {
    u32 bpp{0};
    bool planar{false};
};
FormatShape shape_of(u32 format) {
    switch (format) {
        case 2: return {16};                               // R32G32B32A32_FLOAT
        case 10: case 11: case 13: return {8};             // R16G16B16A16 FLOAT / UNORM / SNORM
        case 16: return {8};                               // R32G32_FLOAT
        case 24: case 28: case 29: case 31: return {4};    // R10G10B10A2 / R8G8B8A8 UNORM, SRGB, SNORM
        case 34: case 35: case 37: case 41: case 42: return {4};  // R16G16 FLOAT/UNORM/SNORM, R32 FLOAT/UINT
        case 49: case 51: return {2};                      // R8G8 UNORM / SNORM
        case 54: case 56: return {2};                      // R16 FLOAT / UNORM
        case 61: case 65: return {1};                      // R8_UNORM, A8_UNORM
        case 87: case 88: case 91: case 93: return {4};    // B8G8R8A8 / B8G8R8X8 (+SRGB)
        case 100: return {4};                              // AYUV
        case 107: return {2};                              // YUY2
        case kDxgiFormatNV12: return {1, true};
        case kDxgiFormatP010: case 105: return {2, true};  // P010, P016
        default: return {};
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// MfDxgiBuffer
// ---------------------------------------------------------------------------

MfDxgiBuffer::MfDxgiBuffer(MfRuntime& rt, GuestAddr texture, u32 subresource, const MfTextureDesc& desc,
                           bool bottom_up, u32 row_bytes, u32 rows, bool sub_exists)
    : MfBufferObject(rt),
      m_texture(texture),
      m_sub(subresource),
      m_desc(desc),
      m_bottom_up(bottom_up),
      m_row_bytes(row_bytes),
      m_rows(rows),
      m_sub_exists(sub_exists) {
    m_max = row_bytes * rows;
    m_cur = 0;  // recorded "GetCurrentLength -> 0" until a lock
}

std::optional<MfIface> MfDxgiBuffer::query(const MfGuid& iid) const {
    if (iid == MfObjectTable::iid(MfIface::MediaBuffer)) return MfIface::MediaBuffer;
    // IMF2DBuffer is answered with the IMF2DBuffer2 cell (single inheritance), as MfBuffer2D does.
    if (iid == kIidIMF2DBuffer || iid == kIidIMF2DBuffer2) return MfIface::Buffer2D2;
    if (iid == kIidIMFDXGIBuffer) return MfIface::DxgiBuffer;
    return std::nullopt;
}

void MfDxgiBuffer::on_final_release(Marshaler& m) {
    std::vector<GuestAddr> drop;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        for (const auto& [k, v] : m_unknowns) drop.push_back(v);
        m_unknowns.clear();
    }
    for (GuestAddr u : drop) m_rt.release(m, u);
    if (m_data != 0 && m_rt.services.heap_free) m_rt.services.heap_free(m_data);
    m_data = 0;
    m_rt.release(m, std::exchange(m_texture, 0));
}

bool MfDxgiBuffer::ensure_shadow() {
    if (m_data != 0) return true;
    if (!m_rt.services.heap_alloc) return false;
    m_data = m_rt.services.heap_alloc(m_max == 0 ? 1 : m_max, 16);
    return m_data != 0;
}

u32 MfDxgiBuffer::refresh(Marshaler& m, bool flipped) {
    if (!m_sub_exists) return kSOk;  // recorded: a lock of an index past the texture succeeds
    if (bridge() == nullptr) return kEFail;
    if (!flipped) return bridge()->read_subresource(m_texture, m_sub, m_data, m_row_bytes);
    // A bottom-up 1D Lock: the image bottom row first (recorded "row 0 lands in texture row: last").
    const GuestAddr stage = m_rt.services.heap_alloc ? m_rt.services.heap_alloc(m_max, 16) : 0;
    if (stage == 0) return kEOutOfMemory;
    u32 hr = bridge()->read_subresource(m_texture, m_sub, stage, m_row_bytes);
    std::vector<u8> row(m_row_bytes);
    for (u32 r = 0; !failed(hr) && r < m_rows; ++r) {
        if (m.memory().read_bytes(stage + u64{r} * m_row_bytes, row.data(), row.size()).is_err() ||
            m.memory().write_bytes(m_data + u64{m_rows - 1 - r} * m_row_bytes, row.data(), row.size()).is_err())
            hr = kEPointer;
    }
    m_rt.services.heap_free(stage);
    return hr;
}

u32 MfDxgiBuffer::store(Marshaler& m, bool flipped) {
    if (!m_sub_exists) return kSOk;
    if (bridge() == nullptr) return kEFail;
    if (!flipped) return bridge()->write_subresource(m_texture, m_sub, m_data, m_row_bytes);
    const GuestAddr stage = m_rt.services.heap_alloc ? m_rt.services.heap_alloc(m_max, 16) : 0;
    if (stage == 0) return kEOutOfMemory;
    u32 hr = kSOk;
    std::vector<u8> row(m_row_bytes);
    for (u32 r = 0; r < m_rows; ++r) {
        if (m.memory().read_bytes(m_data + u64{m_rows - 1 - r} * m_row_bytes, row.data(), row.size()).is_err() ||
            m.memory().write_bytes(stage + u64{r} * m_row_bytes, row.data(), row.size()).is_err())
            hr = kEPointer;
    }
    if (!failed(hr)) hr = bridge()->write_subresource(m_texture, m_sub, stage, m_row_bytes);
    m_rt.services.heap_free(stage);
    return hr;
}

u32 MfDxgiBuffer::enter(Marshaler& m, Nest kind, bool read, bool write) {
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    if (m_nest != Nest::None && m_nest != kind) {
        // Recorded: Lock while Lock2D held -> MF_E_INVALIDREQUEST; Lock2D
        // while Lock held -> MF_E_UNEXPECTED.
        return kind == Nest::Lock1D ? kMfEInvalidRequest : kMfEUnexpected;
    }
    if (!ensure_shadow()) return kEOutOfMemory;
    if (m_nest == Nest::None) {
        if (read) {
            if (const u32 hr = refresh(m, kind == Nest::Lock1D && m_bottom_up); failed(hr)) return hr;
        }
        m_nest = kind;
        m_depth = 0;
        m_nest_writes = false;
    }
    ++m_depth;
    m_nest_writes = m_nest_writes || write;
    m_cur = m_max;  // recorded: after a lock the current length is the maximum
    return kSOk;
}

u32 MfDxgiBuffer::leave(Marshaler& m, Nest kind) {
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    if (m_nest != kind || m_depth == 0) return kHrWasUnlocked;  // recorded unbalanced Unlock / Unlock2D
    if (--m_depth != 0) return kSOk;
    u32 hr = kSOk;
    if (m_nest_writes) hr = store(m, kind == Nest::Lock1D && m_bottom_up);
    m_nest = Nest::None;
    return failed(hr) ? hr : kSOk;
}

u32 MfDxgiBuffer::lock(Marshaler& m, GuestAddr& data) {
    const u32 hr = enter(m, Nest::Lock1D, true, true);
    if (failed(hr)) return hr;
    data = m_data;
    return kSOk;
}

u32 MfDxgiBuffer::unlock(Marshaler& m) { return leave(m, Nest::Lock1D); }

u32 MfDxgiBuffer::set_current_length(u32 n) {
    // Recorded: "SetCurrentLength(38017) above max -> 00000000".
    m_cur = n;
    return kSOk;
}

u32 MfDxgiBuffer::lock2d_size(Marshaler& m, u32 flags, GuestAddr scan0, GuestAddr pitch, GuestAddr start,
                              GuestAddr length) {
    // Learn MF2DBuffer_LockFlags: Read 1, Write 2, ReadWrite 3.
    if (flags != kLockFlagsRead && flags != kLockFlagsWrite && flags != kLockFlagsReadWrite) return kEInvalidArg;
    if (scan0 == 0 || pitch == 0 || start == 0 || length == 0) return kEPointer;
    const bool read = (flags & kLockFlagsRead) != 0;
    const bool write = (flags & kLockFlagsWrite) != 0;
    if (const u32 hr = enter(m, Nest::Lock2D, read, write); failed(hr)) return hr;
    (void)m.write_ptr(scan0, m_data);
    (void)m.write_u32(pitch, m_row_bytes);
    (void)m.write_ptr(start, m_data);
    (void)m.write_u32(length, m_max);  // recorded "len=38016"
    return kSOk;
}

u32 MfDxgiBuffer::contiguous_copy_to(Marshaler& m, GuestAddr dst, u32 len) {
    if (len < m_max) return kEInvalidArg;  // recorded "ContiguousCopyTo(short buffer 38015) -> 80070057"
    if (dst == 0) return kEPointer;
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    if (m_nest != Nest::None) {
        std::vector<u8> bytes(m_max);
        if (m.memory().read_bytes(m_data, bytes.data(), bytes.size()).is_err() ||
            m.memory().write_bytes(dst, bytes.data(), bytes.size()).is_err())
            return kEPointer;
        return kSOk;
    }
    if (!m_sub_exists) return kSOk;
    if (bridge() == nullptr) return kEFail;
    return bridge()->read_subresource(m_texture, m_sub, dst, m_row_bytes);
}

u32 MfDxgiBuffer::contiguous_copy_from(Marshaler& m, GuestAddr src, u32 len) {
    if (len < m_max) return kEInvalidArg;  // recorded "ContiguousCopyFrom(short 38015) -> 80070057"
    if (src == 0) return kEPointer;
    std::lock_guard<std::recursive_mutex> lock(m_mu);
    m_cur = m_max;
    if (m_nest != Nest::None) {
        std::vector<u8> bytes(m_max);
        if (m.memory().read_bytes(src, bytes.data(), bytes.size()).is_err() ||
            m.memory().write_bytes(m_data, bytes.data(), bytes.size()).is_err())
            return kEPointer;
        m_nest_writes = true;
        return kSOk;
    }
    if (!m_sub_exists) return kSOk;
    if (bridge() == nullptr) return kEFail;
    return bridge()->write_subresource(m_texture, m_sub, src, m_row_bytes);
}

u32 MfDxgiBuffer::copy2d_to(Marshaler& m, GuestAddr dest) {
    if (dest == 0) return kEInvalidArg;
    // The image, contiguous, in guest memory: the shadow while locked, else
    // a fresh read of the texture.
    const GuestAddr image = m_rt.services.heap_alloc ? m_rt.services.heap_alloc(m_max, 16) : 0;
    if (image == 0) return kEOutOfMemory;
    u32 hr = contiguous_copy_to(m, image, m_max);
    if (!failed(hr)) {
        if (auto target = m_rt.table.find_as<MfBuffer2D>(dest)) {
            hr = target->geometry().contiguous_length < m_max ? kEInvalidArg
                 : target->from_contiguous(m, image)       ? kSOk
                                                            : kEPointer;
        } else {
            // A guest IMF2DBuffer2: its ContiguousCopyFrom (IMF2DBuffer slot 9).
            const u64 args[3] = {dest, image, m_max};
            hr = m_rt.call(m, dest, 9, args, 3);
        }
    }
    m_rt.services.heap_free(image);
    return hr;
}

u32 MfDxgiBuffer::set_unknown(Marshaler& m, GuestAddr key_addr, GuestAddr unk) {
    MfGuid key;
    if (!MfAttributeStore::read_guid(m, key_addr, key)) return kEPointer;
    GuestAddr drop = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        auto it = std::find_if(m_unknowns.begin(), m_unknowns.end(), [&](const auto& e) { return e.first == key; });
        if (unk == 0) {
            // Recorded: SetUnknown(key, NULL) removes it (GetUnknown -> MF_E_NOT_FOUND).
            if (it != m_unknowns.end()) {
                drop = it->second;
                m_unknowns.erase(it);
            }
        } else {
            if (it != m_unknowns.end()) return kHrObjectAlreadyExists;  // recorded "SetUnknown twice: second"
            m_rt.add_ref(m, unk);
            m_unknowns.emplace_back(key, unk);
        }
    }
    m_rt.release(m, drop);
    return kSOk;
}

u32 MfDxgiBuffer::get_unknown(Marshaler& m, GuestAddr key_addr, GuestAddr riid, GuestAddr out) {
    MfGuid key;
    if (!MfAttributeStore::read_guid(m, key_addr, key)) return kEPointer;
    if (out == 0) return kEPointer;
    GuestAddr unk = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mu);
        auto it = std::find_if(m_unknowns.begin(), m_unknowns.end(), [&](const auto& e) { return e.first == key; });
        if (it == m_unknowns.end()) {
            (void)m.write_ptr(out, 0);
            return kMfENotFound;  // recorded "GetUnknown(missing key) -> c00d36d5"
        }
        unk = it->second;
        m_rt.add_ref(m, unk);  // held across the QI made without the buffer's lock
    }
    const u32 hr = m_rt.query(m, unk, riid, out);
    m_rt.release(m, unk);
    return hr;
}

u64 MfDxgiBuffer::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface == MfIface::DxgiBuffer) {
        switch (slot) {
            case 3:  // GetResource(REFIID, LPVOID*)
                if (m.arg_ptr(2) == 0) return kEPointer;
                return m_rt.query(m, m_texture, m.arg_ptr(1), m.arg_ptr(2));
            case 4:  // GetSubresourceIndex(UINT*)
                return m.write_u32(m.arg_ptr(1), m_sub).is_ok() ? kSOk : kEPointer;
            case 5: return get_unknown(m, m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3));
            case 6: return set_unknown(m, m.arg_ptr(1), m.arg_ptr(2));
            default: return 0x80004001u;
        }
    }
    if (iface == MfIface::Buffer2D || iface == MfIface::Buffer2D2) {
        switch (slot) {
            case 3: {  // Lock2D(BYTE** pbScanline0, LONG* plPitch)
                const GuestAddr ps = m.arg_ptr(1), pp = m.arg_ptr(2);
                if (ps == 0 || pp == 0) return kEPointer;
                if (const u32 hr = enter(m, Nest::Lock2D, true, true); failed(hr)) return hr;
                (void)m.write_ptr(ps, m_data);
                (void)m.write_u32(pp, m_row_bytes);  // recorded pitch = row bytes, positive
                return kSOk;
            }
            case 4: return leave(m, Nest::Lock2D);
            case 5: {  // GetScanline0AndPitch(BYTE**, LONG*)
                const GuestAddr ps = m.arg_ptr(1), pp = m.arg_ptr(2);
                std::lock_guard<std::recursive_mutex> lock(m_mu);
                if (m_nest != Nest::Lock2D) return kHrWasUnlocked;  // recorded "unlocked -> 800702cb"
                if (ps == 0 || pp == 0) return kEPointer;
                (void)m.write_ptr(ps, m_data);
                (void)m.write_u32(pp, m_row_bytes);
                return kSOk;
            }
            case 6:  // IsContiguousFormat(BOOL*): recorded FALSE
                return m.write_u32(m.arg_ptr(1), 0).is_ok() ? kSOk : kEPointer;
            case 7:  // GetContiguousLength(DWORD*)
                return m.write_u32(m.arg_ptr(1), m_max).is_ok() ? kSOk : kEPointer;
            case 8: return contiguous_copy_to(m, m.arg_ptr(1), m.arg32(2));
            case 9: return contiguous_copy_from(m, m.arg_ptr(1), m.arg32(2));
            case 10:
                if (iface != MfIface::Buffer2D2) return 0x80004001u;
                return lock2d_size(m, m.arg32(1), m.arg_ptr(2), m.arg_ptr(3), m.arg_ptr(4), m.arg_ptr(5));
            case 11:
                if (iface != MfIface::Buffer2D2) return 0x80004001u;
                return copy2d_to(m, m.arg_ptr(1));
            default: return 0x80004001u;
        }
    }
    // IMFMediaBuffer: Lock (3) reports max = cur = the maximum (recorded).
    if (slot == 3) {
        const GuestAddr pp = m.arg_ptr(1);
        if (pp == 0) return kEPointer;
        GuestAddr data = 0;
        if (const u32 hr = lock(m, data); failed(hr)) return hr;
        (void)m.write_ptr(pp, data);
        if (const GuestAddr pmax = m.arg_ptr(2); pmax != 0) (void)m.write_u32(pmax, m_max);
        if (const GuestAddr pcur = m.arg_ptr(3); pcur != 0) (void)m.write_u32(pcur, current_length());
        return kSOk;
    }
    return MfBufferObject::call(iface, slot, m);
}

// ---------------------------------------------------------------------------
// Factories
// ---------------------------------------------------------------------------

namespace {

/// Builds the buffer over @p texture (an ID3D11Texture2D cell, one reference
/// handed over) and publishes its IMFMediaBuffer cell.
u32 make_buffer(MfRuntime& rt, Marshaler& m, GuestAddr texture, u32 sub, bool bottom_up, GuestAddr& cell) {
    cell = 0;
    MfD3D11Bridge* b = rt.services.d3d11.get();
    MfTextureDesc desc{};
    if (b == nullptr || b->texture_of(texture) == 0 || !b->texture_desc(b->texture_of(texture), desc)) {
        unimplemented_once("a texture that is not one of Vitreo's D3D11 textures");
        rt.release(m, texture);
        return kMfEUnsupportedD3DType;
    }
    const FormatShape f = shape_of(desc.format);
    if (f.bpp == 0) {
        unimplemented_once("a texture format without a linear 2D layout (block-compressed, packed depth)");
        rt.release(m, texture);
        return kMfEInvalidMediaType;
    }
    // Recorded: "nv12 bottom-up ... -> c00d36b4", P010 too; BGRA bottom-up S_OK.
    if (bottom_up && f.planar) {
        rt.release(m, texture);
        return kMfEInvalidMediaType;
    }
    const u32 mips = std::max(1u, desc.mip_levels);
    const u32 mip = sub % mips;
    const u32 w = std::max(1u, desc.width >> mip), h = std::max(1u, desc.height >> mip);
    const u32 rows = f.planar ? h + h / 2 : h;
    const bool exists = sub < mips * std::max(1u, desc.array_size);
    auto obj = std::make_shared<MfDxgiBuffer>(rt, texture, sub, desc, bottom_up, w * f.bpp, rows, exists);
    cell = rt.table.create(m, obj, MfIface::MediaBuffer);
    if (cell == 0) {
        // The object never got a cell: its final release will not run.
        rt.release(m, texture);
        return kEOutOfMemory;
    }
    return kSOk;
}

}  // namespace

u32 mf_create_dxgi_surface_buffer(MfRuntime& rt, Marshaler& m, GuestAddr riid, GuestAddr surface, u32 subresource,
                                  bool bottom_up, GuestAddr out) {
    MfGuid iid;
    if (riid == 0 || !MfAttributeStore::read_guid(m, riid, iid)) return kEPointer;
    if (out == 0) return kEPointer;
    (void)m.write_ptr(out, 0);
    // Recorded "MFCreateDXGISurfaceBuffer(riid=IID_ID3D11Resource) -> 80070057" and
    // the same for IUnknown, IDXGISurface, IMFAttributes.
    if (iid != kIidID3D11Texture2D) return kEInvalidArg;
    if (surface == 0) return kEPointer;  // recorded "(NULL) -> 80004003"
    const GuestAddr qriid = rt.task_alloc(16);
    const GuestAddr qout = rt.task_alloc(8);
    u32 hr = kEOutOfMemory;
    GuestAddr texture = 0;
    if (qriid != 0 && qout != 0 && MfAttributeStore::write_guid(m, qriid, kIidID3D11Texture2D)) {
        (void)m.write_ptr(qout, 0);
        hr = rt.query(m, surface, qriid, qout);  // recorded non-texture -> E_NOINTERFACE
        if (hr == kSOk) texture = m.read_ptr(qout).value_or(0);
    }
    rt.task_free(qriid);
    rt.task_free(qout);
    if (hr != kSOk || texture == 0) return hr == kSOk ? kENoInterface : hr;
    GuestAddr cell = 0;
    hr = make_buffer(rt, m, texture, subresource, bottom_up, cell);
    if (failed(hr)) return hr;
    (void)m.write_ptr(out, cell);
    return kSOk;
}

u32 mf_create_dxgi_buffer_host(MfRuntime& rt, Marshaler& m, GuestAddr texture, u32 subresource, GuestAddr& cell) {
    rt.add_ref(m, texture);
    return make_buffer(rt, m, texture, subresource, false, cell);
}

// ---------------------------------------------------------------------------
// Format maps
// ---------------------------------------------------------------------------
//
// Learn MFMapDX9FormatToDXGIFormat / MFMapDXGIFormatToDX9Format document the
// pairing; the tables below are the pairs winoracle returned
// (mf_m4_dxgi_probe "== Format maps": every D3DFORMAT below 256, the YUV and
// block FOURCCs, every DXGI_FORMAT 0..132). Anything else maps to 0.

namespace {

constexpr u32 fcc(char a, char b, char c, char d) {
    return u32(u8(a)) | u32(u8(b)) << 8 | u32(u8(c)) << 16 | u32(u8(d)) << 24;
}

struct Pair {
    u32 from, to;
};

constexpr Pair kDx9ToDxgi[] = {
    {21, 87}, {22, 88}, {28, 65}, {31, 24}, {32, 28}, {34, 35}, {36, 11}, {40, 114}, {41, 113}, {50, 61},
    {60, 51}, {63, 31}, {64, 37}, {70, 55}, {75, 45}, {80, 56}, {81, 56}, {82, 40}, {102, 42}, {110, 13},
    {111, 54}, {112, 34}, {113, 10}, {114, 41}, {115, 16}, {116, 2},
    {fcc('N', 'V', '1', '2'), 103}, {fcc('Y', 'U', 'Y', '2'), 107}, {fcc('A', 'Y', 'U', 'V'), 100},
    {fcc('N', 'V', '1', '1'), 110}, {fcc('P', '0', '1', '0'), 104}, {fcc('P', '0', '1', '6'), 105},
    {fcc('Y', '2', '1', '0'), 108}, {fcc('Y', '2', '1', '6'), 109}, {fcc('Y', '4', '1', '0'), 101},
    {fcc('Y', '4', '1', '6'), 102}, {fcc('A', 'I', '4', '4'), 111}, {fcc('I', 'A', '4', '4'), 112},
    {fcc('4', '2', '0', 'O'), 106}, {fcc('D', 'X', 'T', '1'), 71}, {fcc('D', 'X', 'T', '2'), 74},
    {fcc('D', 'X', 'T', '4'), 77},
};

constexpr Pair kDxgiToDx9[] = {
    {2, 116}, {10, 113}, {11, 36}, {13, 110}, {16, 115}, {24, 31}, {28, 32}, {29, 21}, {31, 63}, {34, 112},
    {35, 34}, {37, 64}, {40, 82}, {41, 114}, {42, 102}, {45, 75}, {51, 60}, {54, 111}, {55, 70}, {56, 81},
    {61, 50}, {65, 28}, {71, fcc('D', 'X', 'T', '1')}, {72, fcc('D', 'X', 'T', '1')}, {74, fcc('D', 'X', 'T', '2')},
    {75, fcc('D', 'X', 'T', '2')}, {77, fcc('D', 'X', 'T', '4')}, {78, fcc('D', 'X', 'T', '4')}, {87, 21}, {88, 22},
    {91, 21}, {93, 22}, {100, fcc('A', 'Y', 'U', 'V')}, {101, fcc('Y', '4', '1', '0')}, {102, fcc('Y', '4', '1', '6')},
    {103, fcc('N', 'V', '1', '2')}, {104, fcc('P', '0', '1', '0')}, {105, fcc('P', '0', '1', '6')},
    {106, fcc('4', '2', '0', 'O')}, {107, fcc('Y', 'U', 'Y', '2')}, {108, fcc('Y', '2', '1', '0')},
    {109, fcc('Y', '2', '1', '6')}, {110, fcc('N', 'V', '1', '1')}, {111, fcc('A', 'I', '4', '4')},
    {112, fcc('I', 'A', '4', '4')}, {113, 41}, {114, 40},
};

}  // namespace

u32 mf_map_dx9_to_dxgi(u32 dx9) {
    for (const Pair& p : kDx9ToDxgi)
        if (p.from == dx9) return p.to;
    return 0;
}

u32 mf_map_dxgi_to_dx9(u32 dxgi) {
    for (const Pair& p : kDxgiToDx9)
        if (p.from == dxgi) return p.to;
    return 0;
}

}  // namespace vitreo::winapi::mfplat
