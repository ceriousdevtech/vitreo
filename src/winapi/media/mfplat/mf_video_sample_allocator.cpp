// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_video_sample_allocator.hpp"

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_d3d9_samples.hpp"
#include "winapi/media/mfplat/mf_dxgi_buffer.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"
#include "winapi/media/mfplat/mf_dxgi_manager.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"

#include <cstdio>

namespace vitreo::winapi::inline mfplat {


namespace {

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

/// The YUV DXGI formats (Learn DXGI_FORMAT 100..118 and 130..132): the
/// allocator binds them to nothing by default (recorded NV12 / P010
/// "bind=0"), RGB formats to SHADER_RESOURCE | RENDER_TARGET (recorded
/// RGB32 "bind=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET").
[[nodiscard]] bool yuv_format(u32 dxgi) { return (dxgi >= 100 && dxgi <= 118) || (dxgi >= 130 && dxgi <= 132); }

}  // namespace

std::optional<MfIface> MfVideoSampleAllocator::query(const MfGuid& iid) const {
    if (m_evr) {
        // Recorded "sample allocator interfaces: IID_IMFVideoSampleAllocator
        // IID_IMFVideoSampleAllocatorCallback".
        if (iid == mfdxgi::kIidIMFVideoSampleAllocator) return MfIface::VideoSampleAllocator;
        if (iid == mfdxgi::kIidIMFVideoSampleAllocatorCallback) return MfIface::VideoSampleAllocatorCallback;
        return std::nullopt;
    }
    if (iid == mfdxgi::kIidIMFVideoSampleAllocator || iid == mfdxgi::kIidIMFVideoSampleAllocatorEx) return MfIface::VideoSampleAllocatorEx;
    if (iid == mfdxgi::kIidIMFVideoSampleAllocatorCallback) return MfIface::VideoSampleAllocatorCallback;
    return std::nullopt;  // recorded "allocator QI IID_IMFGetService -> 80004002"
}

u64 MfVideoSampleAllocator::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface == MfIface::VideoSampleAllocatorCallback) {
        switch (slot) {
            case 3: return set_callback(m, m.arg_ptr(1));
            case 4: return free_count(m, m.arg_ptr(1));
            default: return 0x80004001u;
        }
    }
    switch (slot) {
        case 3: return set_directx_manager(m, m.arg_ptr(1));
        case 4: return uninitialize(m);
        case 5: return initialize(m, m.arg32(1), m.arg_ptr(2));
        case 6: return allocate(m, m.arg_ptr(1));
        case 7:
            if (iface != MfIface::VideoSampleAllocatorEx) return 0x80004001u;
            return initialize_ex(m, m.arg32(1), m.arg32(2), m.arg_ptr(3), m.arg_ptr(4));
        default: return 0x80004001u;
    }
}

void MfVideoSampleAllocator::drop_pool(Marshaler& m, std::vector<Slot>& pool) {
    MfRuntime& rt = m_mgr.runtime();
    for (Slot& s : pool) {
        if (!s.out) rt.release(m, s.sample);  // a free sample: the pool's reference
        rt.release(m, s.callback);            // an outstanding sample keeps its own on the callback
    }
    pool.clear();
}

void MfVideoSampleAllocator::on_final_release(Marshaler& m) {
    std::vector<Slot> pool;
    GuestAddr manager = 0, notify = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        pool.swap(m_pool);
        m_initialized = false;
        ++m_generation;
        manager = std::exchange(m_manager, 0);
        notify = std::exchange(m_notify, 0);
    }
    drop_pool(m, pool);
    m_mgr.runtime().release(m, manager);
    m_mgr.runtime().release(m, notify);  // recorded "notify refcount after allocator release -> 1"
}

u32 MfVideoSampleAllocator::uninitialize(Marshaler& m) {
    std::vector<Slot> pool;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        pool.swap(m_pool);
        m_initialized = false;
        ++m_generation;
    }
    drop_pool(m, pool);
    return mfdxgi::kSOk;
}

void MfVideoSampleAllocator::detach(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        m_detached = true;
    }
    (void)uninitialize(m);
}

u32 MfVideoSampleAllocator::set_directx_manager(Marshaler& m, GuestAddr manager) {
    MfRuntime& rt = m_mgr.runtime();
    GuestAddr qi_mgr = 0;
    if (manager != 0) {
        const GuestAddr scratch = rt.task_alloc(24);
        if (scratch == 0) return mfdxgi::kEOutOfMemory;
        u32 hr = mfdxgi::kEOutOfMemory;
        if (m_evr) {
            // evr.dll's allocator: an IDirect3DDeviceManager9 only.
            if (MfAttributeStore::write_guid(m, scratch, mft::IID_IDirect3DDeviceManager9)) {
                (void)m.write_ptr(scratch + 16, 0);
                hr = rt.query(m, manager, scratch, scratch + 16);
                if (hr == mfdxgi::kSOk) qi_mgr = m.read_ptr(scratch + 16).value_or(0);
            }
        } else if (MfAttributeStore::write_guid(m, scratch, mfdxgi::kIidIMFDXGIDeviceManager)) {
            (void)m.write_ptr(scratch + 16, 0);
            hr = rt.query(m, manager, scratch, scratch + 16);
            if (hr == mfdxgi::kSOk) qi_mgr = m.read_ptr(scratch + 16).value_or(0);
            if (hr != mfdxgi::kSOk && MfAttributeStore::write_guid(m, scratch, mft::IID_IDirect3DDeviceManager9)) {
                (void)m.write_ptr(scratch + 16, 0);
                if (rt.query(m, manager, scratch, scratch + 16) == mfdxgi::kSOk) {
                    rt.release(m, m.read_ptr(scratch + 16).value_or(0));
                    static bool said = false;
                    if (!std::exchange(said, true))
                        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat.dll!IMFVideoSampleAllocator::SetDirectXManager: "
                                             "IDirect3DDeviceManager9 (D3D9 samples)\n");
                }
            }
        }
        rt.task_free(scratch);
        // Recorded: a non-manager (and the device itself) -> E_NOINTERFACE, the
        // allocator stays as it was.
        if (hr != mfdxgi::kSOk || qi_mgr == 0) return hr == mfdxgi::kSOk ? mfdxgi::kENoInterface : hr;
    }
    (void)uninitialize(m);  // recorded: "AllocateSample after SetDirectXManager(NULL) -> c00d36b6"
    GuestAddr old = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        old = std::exchange(m_manager, qi_mgr);
    }
    rt.release(m, old);
    return mfdxgi::kSOk;
}

u32 MfVideoSampleAllocator::read_config(Marshaler& m, GuestAddr attrs, GuestAddr type, Config& out) {
    u32 hr = mfdxgi::kSOk;
    auto t = m_mgr.types().read_type(m, type, hr);
    if (!t) return hr;
    const auto size = mfconv::get_u64(*t, mfguid::MF_MT_FRAME_SIZE);
    const auto sub = mfconv::get_guid(*t, mfguid::MF_MT_SUBTYPE);
    if (!size || !sub) return mfdxgi::kMfEAttributeNotFound;  // recorded "partial type -> c00d36e6"
    out.width = static_cast<u32>(*size >> 32);
    out.height = static_cast<u32>(*size);
    out.subtype = *sub;
    mfconv::Items a;
    if (attrs != 0) {
        auto r = m_mgr.types().read_type(m, attrs, hr);
        if (!r) return hr;
        a = std::move(*r);
    }
    // UINT32 attributes only: recorded "BINDFLAGS as string" is ignored.
    const auto u32_attr = [&](const MfGuid& key) -> std::optional<u32> {
        const auto* it = mfconv::find(a, key);
        if (it == nullptr || it->vt != kVtUi4) return std::nullopt;
        return it->u32v;
    };
    out.buffers_per_sample = std::max(1u, u32_attr(mfdxgi::MF_SA_BUFFERS_PER_SAMPLE).value_or(1));
    {
        std::lock_guard<std::mutex> lock(m_mu);
        out.d3d = m_manager != 0;
    }
    if (m_evr) {
        // One surface per sample, D3DFORMAT = the subtype's Data1 (Learn
        // "Video Subtype GUIDs": FOURCC or D3DFORMAT).
        out.buffers_per_sample = 1;
        return mfdxgi::kSOk;
    }
    if (!out.d3d) return mfdxgi::kSOk;
    const u32 format = mf_map_dx9_to_dxgi(out.subtype.data1);
    if (format == 0) return mfdxgi::kEInvalidArg;  // recorded "[YV12 176x144] InitializeSampleAllocatorEx -> 80070057"
    MfTextureDesc d{};
    d.width = out.width;
    d.height = out.height;
    d.format = format;
    d.bind_flags = yuv_format(format) ? 0u : (mfdxgi::kBindShaderResource | mfdxgi::kBindRenderTarget);
    if (auto b = u32_attr(mfdxgi::MF_SA_D3D11_BINDFLAGS)) d.bind_flags = *b;
    switch (u32_attr(mfdxgi::MF_SA_D3D11_USAGE).value_or(mfdxgi::kUsageDefault)) {
        case mfdxgi::kUsageDefault: case mfdxgi::kUsageDynamic: d.usage = mfdxgi::kUsageDefault; break;  // recorded DYNAMIC -> DEFAULT
        case mfdxgi::kUsageStaging:
            d.usage = mfdxgi::kUsageStaging;
            d.cpu_access_flags = mfdxgi::kCpuAccessRead | mfdxgi::kCpuAccessWrite;  // recorded "cpu=196608"
            break;
        default: return mfdxgi::kEInvalidArg;  // recorded "[USAGE=IMMUTABLE] -> 80070057"
    }
    const bool shared = u32_attr(mfdxgi::MF_SA_D3D11_SHARED).value_or(0) != 0;
    const bool nomutex = u32_attr(mfdxgi::MF_SA_D3D11_SHARED_WITHOUT_MUTEX).value_or(0) != 0;
    if (shared && nomutex) return mfdxgi::kEInvalidArg;  // recorded
    if (shared) d.misc_flags = mfdxgi::kMiscSharedKeyedMutex;
    if (nomutex) d.misc_flags = mfdxgi::kMiscShared;
    // Recorded on winoracle (an adapter without protected or displayable
    // video surfaces): both refused at initialisation.
    if (u32_attr(mfdxgi::MF_SA_D3D11_HW_PROTECTED).value_or(0) != 0 ||
        u32_attr(mfdxgi::MF_SA_D3D11_ALLOCATE_DISPLAYABLE_RESOURCES).value_or(0) != 0)
        return mfdxgi::kEInvalidArg;
    out.tex = d;
    return mfdxgi::kSOk;
}

u32 MfVideoSampleAllocator::make_d3d_buffers(Marshaler& m, const Config& c, GuestAddr sample) {
    MfRuntime& rt = m_mgr.runtime();
    GuestAddr manager = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        manager = m_manager;
        rt.add_ref(m, manager);
    }
    MfLockedDevice dev;
    u32 hr = mf_lock_manager_device(rt, m_mgr.dxgi(), m, manager, dev);
    const GuestAddr desc = hr == mfdxgi::kSOk ? rt.task_alloc(64) : 0;
    if (hr == mfdxgi::kSOk && desc == 0) hr = mfdxgi::kEOutOfMemory;
    auto obj = m_mgr.samples().find(sample);
    for (u32 i = 0; hr == mfdxgi::kSOk && i < c.buffers_per_sample; ++i) {
        // D3D11_TEXTURE2D_DESC (d3d11.h): Width, Height, MipLevels, ArraySize,
        // Format, SampleDesc{Count, Quality}, Usage, BindFlags, CPUAccessFlags, MiscFlags.
        const u32 fields[11] = {c.tex.width, c.tex.height, 1, 1, c.tex.format, 1, 0,
                                c.tex.usage, c.tex.bind_flags, c.tex.cpu_access_flags, c.tex.misc_flags};
        for (u32 k = 0; k < 11; ++k) (void)m.write_u32(desc + 4 * k, fields[k]);
        (void)m.write_ptr(desc + 48, 0);
        const u64 args[4] = {dev.device, desc, 0, desc + 48};
        hr = rt.call(m, dev.device, 5, args, 4);  // ID3D11Device::CreateTexture2D
        if (hr != mfdxgi::kSOk) break;
        const GuestAddr tex = m.read_ptr(desc + 48).value_or(0);
        GuestAddr buffer = 0;
        hr = mf_create_dxgi_buffer_host(rt, m, tex, 0, buffer);
        rt.release(m, tex);
        if (hr != mfdxgi::kSOk) break;
        obj->add_buffer(m, buffer);
        (void)rt.table.release(m, buffer);
    }
    rt.task_free(desc);
    mf_unlock_manager_device(rt, m_mgr.dxgi(), m, dev);
    rt.release(m, manager);
    return hr;
}

u32 MfVideoSampleAllocator::make_d3d9_buffer(Marshaler& m, const Config& c, GuestAddr sample) {
    MfRuntime& rt = m_mgr.runtime();
    GuestAddr manager = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        manager = m_manager;
        rt.add_ref(m, manager);
    }
    if (manager == 0) return mfdxgi::kMfENotInitialized;
    const GuestAddr scratch = rt.task_alloc(32);
    if (scratch == 0) {
        rt.release(m, manager);
        return mfdxgi::kEOutOfMemory;
    }
    // IDirect3DDeviceManager9 (dxva2api.h): OpenDeviceHandle 4,
    // CloseDeviceHandle 5, LockDevice 7, UnlockDevice 8.
    (void)m.write_ptr(scratch, 0);
    const u64 open_args[2] = {manager, scratch};
    u32 hr = rt.call(m, manager, 4, open_args, 2);
    const u64 h = hr == mfdxgi::kSOk ? m.read_ptr(scratch).value_or(0) : 0;
    GuestAddr device = 0;
    if (hr == mfdxgi::kSOk) {
        (void)m.write_ptr(scratch + 8, 0);
        const u64 lock_args[4] = {manager, h, scratch + 8, 1};
        hr = rt.call(m, manager, 7, lock_args, 4);
        if (hr == mfdxgi::kSOk) device = m.read_ptr(scratch + 8).value_or(0);
    }
    if (hr == mfdxgi::kSOk && device != 0) {
        // IDirect3DDevice9::CreateOffscreenPlainSurface(UINT Width, UINT Height,
        // D3DFORMAT Format, D3DPOOL Pool, IDirect3DSurface9** ppSurface,
        // HANDLE* pSharedHandle) (d3d9.h slot 36), D3DPOOL_DEFAULT 0.
        (void)m.write_ptr(scratch + 16, 0);
        const u64 args[7] = {device, c.width, c.height, c.subtype.data1, 0, scratch + 16, 0};
        hr = rt.call(m, device, 36, args, 7);
        const GuestAddr surface = hr == mfdxgi::kSOk ? m.read_ptr(scratch + 16).value_or(0) : 0;
        if (hr == mfdxgi::kSOk && surface == 0) hr = mfdxgi::kEFail;
        if (surface != 0) {
            GuestAddr buffer = 0;
            hr = mf_create_d3d9_surface_buffer_host(rt, m, surface, buffer);
            rt.release(m, surface);  // the buffer holds its own reference
            if (hr == mfdxgi::kSOk) {
                if (auto obj = m_mgr.samples().find(sample)) obj->add_buffer(m, buffer);
                (void)rt.table.release(m, buffer);
            }
        }
        const u64 unlock_args[3] = {manager, h, 0};
        (void)rt.call(m, manager, 8, unlock_args, 3);
        rt.release(m, device);  // LockDevice's reference
    }
    if (h != 0) {
        const u64 close_args[2] = {manager, h};
        (void)rt.call(m, manager, 5, close_args, 2);
    }
    rt.task_free(scratch);
    rt.release(m, manager);
    return hr;
}

u32 MfVideoSampleAllocator::make_sample(Marshaler& m, const Config& c, GuestAddr& sample) {
    MfRuntime& rt = m_mgr.runtime();
    sample = 0;
    const GuestAddr out = rt.task_alloc(8);
    if (out == 0) return mfdxgi::kEOutOfMemory;
    u32 hr = m_mgr.samples().create_tracked(m, out);
    const GuestAddr tracked = hr == mfdxgi::kSOk ? m.read_ptr(out).value_or(0) : 0;
    auto obj = tracked != 0 ? m_mgr.samples().find(tracked) : nullptr;
    if (hr == mfdxgi::kSOk && obj) {
        sample = rt.table.primary_cell(*obj);  // the IMFSample cell, same reference
        if (m_evr) {
            obj->enable_desired_sample();  // recorded "sample from NULL interfaces: ... IID_IMFDesiredSample"
            hr = make_d3d9_buffer(m, c, sample);
        } else if (c.d3d) {
            hr = make_d3d_buffers(m, c, sample);
        } else {
            // Recorded: one MFCreate2DMediaBuffer(w, h, FOURCC, FALSE) per buffer ("max=41472").
            for (u32 i = 0; hr == mfdxgi::kSOk && i < c.buffers_per_sample; ++i) {
                hr = m_mgr.buffers().create_2d(m, c.width, c.height, c.subtype.data1, false, out);
                if (hr != mfdxgi::kSOk) break;
                const GuestAddr b = m.read_ptr(out).value_or(0);
                obj->add_buffer(m, b);
                (void)rt.table.release(m, b);
            }
        }
        if (hr != mfdxgi::kSOk) {
            (void)rt.table.release(m, sample);
            sample = 0;
        }
    }
    rt.task_free(out);
    return hr;
}

u32 MfVideoSampleAllocator::initialize(Marshaler& m, u32 requested, GuestAddr type) {
    if (m_evr) {
        if (type == 0) return mfdxgi::kEPointer;  // recorded "InitializeSampleAllocator(NULL type) -> 80004003"
        bool manager = false;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            manager = m_manager != 0;
            // Recorded "ssa allocator InitializeSampleAllocator after sink Shutdown -> c00d36b4".
            if (m_detached) return 0xC00D36B4u;  // MF_E_INVALIDMEDIATYPE
        }
        // Recorded "InitializeSampleAllocator before manager -> 00000000";
        // without a device no surface can be made, so nothing is allocated.
        if (!manager) return mfdxgi::kSOk;
        return initialize_ex(m, requested, requested, 0, type);  // (0, type) recorded S_OK: an empty pool
    }
    // Recorded "InitializeSampleAllocator(0, NV12 176x144) -> 80070057".
    if (requested == 0) return type == 0 ? mfdxgi::kEPointer : mfdxgi::kEInvalidArg;
    return initialize_ex(m, requested, requested, 0, type);
}

u32 MfVideoSampleAllocator::initialize_ex(Marshaler& m, u32 initial, u32 maximum, GuestAddr attrs, GuestAddr type) {
    if (type == 0) return mfdxgi::kEPointer;                         // recorded "(4, NULL type) -> 80004003"
    if (maximum != 0 && initial > maximum) return mfdxgi::kEInvalidArg;  // recorded "(4, 2) initial exceeds max"
    if (maximum == 0 && initial != 0) return mfdxgi::kEInvalidArg;
    // (evr mode: the pool is exactly `maximum`, 0 included.)
    Config c;
    if (const u32 hr = read_config(m, attrs, type, c); hr != mfdxgi::kSOk) return hr;
    (void)uninitialize(m);  // recorded "InitializeSampleAllocator again while initialised -> 00000000"
    u64 gen = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        m_config = c;
        m_max = maximum;
        m_initialized = true;
        gen = m_generation;
    }
    for (u32 i = 0; i < initial; ++i) {
        GuestAddr s = 0;
        const u32 hr = make_sample(m, c, s);
        if (hr != mfdxgi::kSOk) {
            (void)uninitialize(m);  // recorded "[BINDFLAGS=DECODER] InitializeSampleAllocatorEx(2, 3) -> 80070057"
            return hr;
        }
        std::weak_ptr<MfVideoSampleAllocator> weak = shared_from_this();
        auto cb = std::make_shared<MfHostCallbackObject>([weak, s, gen](Marshaler& wm, GuestAddr) {
            if (auto self = weak.lock()) self->returned(wm, s, gen);
        });
        const GuestAddr cb_cell = m_mgr.runtime().table.create(m, cb, MfIface::AsyncCallback);
        std::lock_guard<std::mutex> lock(m_mu);
        m_pool.push_back(Slot{s, cb_cell, false});
    }
    return mfdxgi::kSOk;
}

u32 MfVideoSampleAllocator::hand_out(Marshaler& m, Slot& slot, GuestAddr out) {
    MfRuntime& rt = m_mgr.runtime();
    auto obj = m_mgr.samples().find(slot.sample);
    if (!obj) return mfdxgi::kEFail;
    if (const u32 hr = obj->set_allocator(m, slot.callback, 0); hr != mfdxgi::kSOk) return hr;
    // The outstanding sample keeps the allocator alive (recorded
    // "allocator final Release -> 1" with a sample on its way back).
    (void)rt.table.add_ref(rt.table.primary_cell(*this));
    slot.out = true;
    (void)m.write_ptr(out, slot.sample);
    return mfdxgi::kSOk;
}

u32 MfVideoSampleAllocator::allocate(Marshaler& m, GuestAddr out) {
    if (out == 0) return mfdxgi::kEPointer;  // recorded "AllocateSample(NULL) -> 80004003"
    Config c;
    u64 gen = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        (void)m.write_ptr(out, 0);
        if (!m_initialized) return mfdxgi::kMfENotInitialized;  // recorded "before init" / "after uninit"
        for (Slot& s : m_pool) {
            if (s.out) continue;
            return hand_out(m, s, out);
        }
        // Recorded "#5 -> c00d4a3e"; evr.dll's allocator "AllocateSample 2 -> 80041002".
        // The stream sink's allocator: recorded "ssa untyped allocator AllocateSample 3 -> c00d4a3e".
        if (m_evr && m_pool.size() >= m_max) return m_sink ? mfdxgi::kMfESampleAllocatorEmpty : 0x80041002u;
        if (m_max != 0 && m_pool.size() >= m_max) return mfdxgi::kMfESampleAllocatorEmpty;
        c = m_config;
        gen = m_generation;
    }
    GuestAddr s = 0;
    if (const u32 hr = make_sample(m, c, s); hr != mfdxgi::kSOk) return hr;
    std::weak_ptr<MfVideoSampleAllocator> weak = shared_from_this();
    auto cb = std::make_shared<MfHostCallbackObject>([weak, s, gen](Marshaler& wm, GuestAddr) {
        if (auto self = weak.lock()) self->returned(wm, s, gen);
    });
    const GuestAddr cb_cell = m_mgr.runtime().table.create(m, cb, MfIface::AsyncCallback);
    std::lock_guard<std::mutex> lock(m_mu);
    if (gen != m_generation || !m_initialized) {
        // Uninitialised meanwhile: the new sample is not the pool's.
        (void)m_mgr.runtime().table.release(m, s);
        (void)m_mgr.runtime().table.release(m, cb_cell);
        return mfdxgi::kMfENotInitialized;
    }
    m_pool.push_back(Slot{s, cb_cell, false});
    return hand_out(m, m_pool.back(), out);
}

void MfVideoSampleAllocator::returned(Marshaler& m, GuestAddr sample, u64 generation) {
    MfRuntime& rt = m_mgr.runtime();
    std::shared_ptr<MfSampleObject> obj;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (generation == m_generation && m_initialized) {
            for (const Slot& s : m_pool)
                if (s.sample == sample && s.out) obj = m_mgr.samples().find(sample);
        }
        if (obj) (void)rt.table.add_ref(sample);  // the pool's reference again
    }
    GuestAddr notify = 0;
    std::function<void(Marshaler&)> waiter;
    if (obj) {
        // Recorded "recycled sample: probe key c00d36e6 time c00d36c8"; the
        // attribute store may release guest objects, so no lock is held.
        obj->reset_for_reuse(m);
        std::lock_guard<std::mutex> lock(m_mu);
        bool kept = false;
        if (generation == m_generation && m_initialized) {
            for (Slot& s : m_pool)
                if (s.sample == sample) s.out = false, kept = true;
        }
        if (!kept) (void)rt.table.release(m, sample);  // uninitialised meanwhile
        if (kept && m_notify != 0) {
            notify = m_notify;
            rt.add_ref(m, notify);
        }
        if (kept) waiter = std::move(m_waiter), m_waiter = nullptr;
    }
    if (waiter) waiter(m);
    if (notify != 0) {
        // On the work-queue thread (recorded "thread=different"), no lock held.
        const u64 args[1] = {notify};
        (void)rt.call(m, notify, 3, args, 1);  // IMFVideoSampleAllocatorNotify::NotifyRelease
        rt.release(m, notify);
    }
    // The reference hand_out took for the outstanding sample.
    (void)rt.table.release(m, rt.table.primary_cell(*this));
}

void MfVideoSampleAllocator::set_host_waiter(std::function<void(Marshaler&)> f) {
    std::lock_guard<std::mutex> lock(m_mu);
    m_waiter = std::move(f);
}

u32 MfVideoSampleAllocator::set_callback(Marshaler& m, GuestAddr notify) {
    MfRuntime& rt = m_mgr.runtime();
    rt.add_ref(m, notify);  // recorded "notify refcount held -> 2"
    GuestAddr old = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        old = std::exchange(m_notify, notify);
    }
    rt.release(m, old);  // recorded "notify refcount after SetCallback(NULL) -> 1"
    return mfdxgi::kSOk;
}

u32 MfVideoSampleAllocator::free_count(Marshaler& m, GuestAddr out) {
    if (out == 0) return mfdxgi::kEPointer;
    u32 n = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        for (const Slot& s : m_pool) n += s.out ? 0 : 1;
    }
    return m.write_u32(out, n).is_ok() ? mfdxgi::kSOk : mfdxgi::kEPointer;
}

u32 mf_create_video_sample_allocator(MfPlatManager& mgr, Marshaler& m, GuestAddr riid, GuestAddr out) {
    MfGuid iid;
    if (out == 0) return mfdxgi::kEPointer;
    (void)m.write_ptr(out, 0);
    if (riid == 0 || !MfAttributeStore::read_guid(m, riid, iid)) return mfdxgi::kEPointer;
    MfIface face{};
    if (iid == mfdxgi::kIidIMFVideoSampleAllocator || iid == mfdxgi::kIidIMFVideoSampleAllocatorEx || iid == kIID_IUnknown)
        face = MfIface::VideoSampleAllocatorEx;
    else if (iid == mfdxgi::kIidIMFVideoSampleAllocatorCallback)
        face = MfIface::VideoSampleAllocatorCallback;
    else
        return mfdxgi::kENoInterface;
    auto obj = std::make_shared<MfVideoSampleAllocator>(mgr);
    MfRuntime& rt = mgr.runtime();
    const GuestAddr primary = rt.table.create(m, obj, MfIface::VideoSampleAllocatorEx);
    if (primary == 0) return mfdxgi::kEOutOfMemory;
    const GuestAddr cell = face == MfIface::VideoSampleAllocatorEx ? primary : rt.table.cell_for(m, obj, face);
    if (cell == 0) {
        (void)rt.table.release(m, primary);
        return mfdxgi::kEOutOfMemory;
    }
    (void)m.write_ptr(out, cell);
    return mfdxgi::kSOk;
}

}  // namespace vitreo::winapi::mfplat

namespace vitreo::winapi::inline mfplat {

u32 evr_create_video_sample_allocator(MfPlatManager& mgr, Marshaler& m, GuestAddr riid, GuestAddr out) {
    MfGuid iid;
    // Recorded "MFCreateVideoSampleAllocator(NULL) -> 80004003".
    if (out == 0) return mfdxgi::kEPointer;
    (void)m.write_ptr(out, 0);
    if (riid == 0 || !MfAttributeStore::read_guid(m, riid, iid)) return mfdxgi::kEPointer;
    MfIface face{};
    if (iid == mfdxgi::kIidIMFVideoSampleAllocator || iid == kIID_IUnknown)
        face = MfIface::VideoSampleAllocator;
    else if (iid == mfdxgi::kIidIMFVideoSampleAllocatorCallback)
        face = MfIface::VideoSampleAllocatorCallback;
    else
        return mfdxgi::kENoInterface;  // recorded "(IMFTransform) -> 80004002"
    auto obj = std::make_shared<MfVideoSampleAllocator>(mgr, true);
    MfRuntime& rt = mgr.runtime();
    const GuestAddr primary = rt.table.create(m, obj, MfIface::VideoSampleAllocator);
    if (primary == 0) return mfdxgi::kEOutOfMemory;
    const GuestAddr cell = face == MfIface::VideoSampleAllocator ? primary : rt.table.cell_for(m, obj, face);
    if (cell == 0) {
        (void)rt.table.release(m, primary);
        return mfdxgi::kEOutOfMemory;
    }
    (void)m.write_ptr(out, cell);
    return mfdxgi::kSOk;
}

}  // namespace vitreo::winapi::mfplat
