// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_d3d9_samples.hpp"

#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"

#include <utility>

namespace vitreo::winapi::inline mfplat {

namespace {
constexpr u32 kSOk = 0;
constexpr u32 kENotImpl = 0x80004001u;
constexpr u32 kEPointer = 0x80004003u;
constexpr u32 kEOutOfMemory = 0x8007000Eu;
constexpr u32 kMfEUnsupportedService = 0xc00d36bau;  // MF_E_UNSUPPORTED_SERVICE
}  // namespace

std::optional<MfIface> MfD3D9SurfaceBuffer::query(const MfGuid& iid) const {
    if (iid == MfObjectTable::iid(MfIface::GetService)) return MfIface::GetService;
    return MfBufferObject::query(iid);  // recorded "surface buffer QI IMF2DBuffer -> 80004002"
}

u64 MfD3D9SurfaceBuffer::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface == MfIface::GetService) {
        if (slot != 3) return kENotImpl;
        // GetService(REFGUID guidService, REFIID riid, LPVOID* ppvObject)
        const GuestAddr service = m.arg_ptr(1), riid = m.arg_ptr(2), out = m.arg_ptr(3);
        if (out == 0 || service == 0 || riid == 0) return kEPointer;
        (void)m.write_ptr(out, 0);
        MfGuid g{};
        if (!MfAttributeStore::read_guid(m, service, g)) return kEPointer;
        if (g != mft::MR_BUFFER_SERVICE) return kMfEUnsupportedService;
        // Recorded "MR_BUFFER_SERVICE IDirect3DSurface9 -> 00000000 same surface".
        return m_rt.query(m, m_surface, riid, out);
    }
    // Recorded "surface buffer GetMaxLength -> 80004001 52428" (out untouched).
    if (slot == 7) return kENotImpl;
    return MfBufferObject::call(iface, slot, m);
}

u32 MfD3D9SurfaceBuffer::lock(Marshaler& m, GuestAddr& data) {
    (void)m;
    data = 0;
    return kENotImpl;  // recorded "surface buffer Lock -> 80004001"
}

void MfD3D9SurfaceBuffer::on_final_release(Marshaler& m) {
    m_rt.release(m, std::exchange(m_surface, 0));
}

u32 mf_create_d3d9_surface_buffer_host(MfRuntime& rt, Marshaler& m, GuestAddr surface, GuestAddr& cell) {
    cell = 0;
    rt.add_ref(m, surface);
    auto b = std::make_shared<MfD3D9SurfaceBuffer>(rt, surface);
    cell = rt.table.create(m, b, MfIface::MediaBuffer);
    if (cell == 0) {
        rt.release(m, surface);
        return kEOutOfMemory;
    }
    return kSOk;
}

}  // namespace vitreo::winapi::mfplat
