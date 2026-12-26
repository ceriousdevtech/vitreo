// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_d3d_output.hpp"

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_dxgi_buffer.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"
#include "winapi/media/mfplat/mf_dxgi_manager.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"

namespace vitreo::winapi::inline mft {

namespace dx = mfdxgi;

MftD3DOutput::~MftD3DOutput() = default;

bool MftD3DOutput::texture_subtype(const MfGuid& subtype) {
    return subtype == mft::MFVideoFormat_NV12 || subtype == mft::MFVideoFormat_P010;
}

namespace {

/// CloseDeviceHandle and the manager reference of a manager a decoder held.
void close_held(MfPlatManager& mgr, Marshaler& m, GuestAddr manager, u64 handle) {
    if (manager == 0) return;
    MfRuntime& rt = mgr.runtime();
    if (handle != 0) {
        if (auto own = mgr.dxgi().find(manager)) {
            (void)own->close_handle(handle);
        } else {
            const u64 close_args[2] = {manager, handle};
            (void)rt.call(m, manager, 3, close_args, 2);
        }
    }
    rt.release(m, manager);
}

}  // namespace

void MftD3DOutput::attach(Marshaler& m, GuestAddr manager, u64 handle) {
    GuestAddr old = 0;
    u64 old_handle = 0;
    std::vector<Pooled> pool;
    GuestAddr array = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        old = std::exchange(m_manager, manager);
        old_handle = std::exchange(m_handle, handle);
        ++m_wake;
        pool.swap(m_pool);  // textures of the old device
        array = std::exchange(m_array, SliceArray{}).texture;  // outstanding slices keep it through their buffers
        if (old != 0 && m_busy) {
            // A device section is using the handle: it closes it when it ends.
            m_retired.emplace_back(old, old_handle);
            old = 0;
        }
    }
    m_cv.notify_all();
    release_all(m, pool);
    if (array != 0) m_mgr.runtime().release(m, array);
    close_held(m_mgr, m, old, old_handle);
}

GuestAddr MftD3DOutput::array_texture() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_array.texture;
}

void MftD3DOutput::release_all(Marshaler& m, std::vector<Pooled>& list) {
    for (const Pooled& e : list) (void)m_mgr.runtime().table.release(m, e.sample);
    list.clear();
}

void MftD3DOutput::close_retired(Marshaler& m) {
    std::vector<std::pair<GuestAddr, u64>> retired;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        retired.swap(m_retired);
    }
    for (const auto& [mgr, h] : retired) close_held(m_mgr, m, mgr, h);
}

usize MftD3DOutput::pooled() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_pool.size();
}

void MftD3DOutput::detach(Marshaler& m) { attach(m, 0, 0); }

bool MftD3DOutput::active() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_manager != 0;
}

bool MftD3DOutput::device_replaced(Marshaler& m) {
    GuestAddr manager = 0;
    u64 handle = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (std::exchange(m_reopened, false)) return true;
        manager = m_manager;
        handle = m_handle;
    }
    if (manager == 0 || handle == 0) return false;
    // Learn IMFDXGIDeviceManager::TestDevice: MF_E_DXGI_NEW_VIDEO_DEVICE when
    // ResetDevice replaced the device behind the handle.
    u32 hr = dx::kSOk;
    if (auto own = m_mgr.dxgi().find(manager)) {
        hr = own->test_device(handle);
    } else {
        const u64 args[2] = {manager, handle};
        hr = m_mgr.runtime().call(m, manager, 8, args, 2);
    }
    return hr == dx::kMfEDxgiNewVideoDevice;
}

GuestAddr MftD3DOutput::manager() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_manager;
}

u32 MftD3DOutput::outstanding() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_out;
}

u64 MftD3DOutput::wait_generation() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_wake;
}

bool MftD3DOutput::wait_for_slot(u32 cap, u64 generation) {
    std::unique_lock<std::mutex> lock(m_mu);
    m_cv.wait(lock, [&] { return m_wake != generation || m_out < cap; });
    return m_wake == generation;
}

bool MftD3DOutput::slice_free_locked(const std::set<u64>& occupied, u32 slices) const {
    usize busy = occupied.size();
    u64 last = 0;
    for (u64 t : m_out_tags) {  // ordered: equal tags are adjacent
        if (t == last) continue;
        last = t;
        if (!occupied.contains(t)) ++busy;
    }
    return busy + 1 <= slices;
}

bool MftD3DOutput::wait_for_slice(const std::set<u64>& occupied, u32 slices,
                                  u64 generation) {
    std::unique_lock<std::mutex> lock(m_mu);
    m_cv.wait(lock, [&] {
        return m_wake != generation || slice_free_locked(occupied, slices);
    });
    return m_wake == generation;
}

void MftD3DOutput::cancel_waits() {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        ++m_wake;
    }
    m_cv.notify_all();
}

bool MftD3DOutput::returned(Marshaler& m, MfSampleObject& s, const Pooled* reuse, u64 tag) {
    (void)s;
    bool kept = false;
    bool surface_kept = reuse != nullptr && reuse->surface != nullptr;
    if (surface_kept) {
        // The picture goes now (once the work queued on the texture has
        // executed), so the host decoder can recycle its surface; the
        // texture keeps the surface itself until a later picture on it.
        MfD3D11Bridge* bridge = m_mgr.runtime().services.d3d11.get();
        surface_kept = bridge != nullptr && bridge->set_surface_keep_alive(reuse->texture, nullptr) == dx::kSOk;
    }
    std::vector<Pooled> evicted;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_out != 0) --m_out;
        if (tag != 0)
            if (auto it = m_out_tags.find(tag); it != m_out_tags.end()) m_out_tags.erase(it);
        const bool slice = reuse != nullptr && reuse->slice != kWhole;
        const bool current = slice && reuse->texture == m_array.texture && reuse->slice < m_array.busy.size();
        if (current) m_array.busy[reuse->slice] = false;
        const bool keepable = reuse != nullptr && (reuse->surface == nullptr || surface_kept);
        if (keepable && m_manager != 0 && (!slice || current)) {
            // Kept for the next copy of this description (zero copy: the
            // next picture on this surface): the pool's reference.
            (void)m_mgr.runtime().table.add_ref(reuse->sample);
            m_pool.push_back(*reuse);
            kept = true;
            if (reuse->surface != nullptr) {
                usize n = 0;
                for (const Pooled& e : m_pool) n += e.surface != nullptr ? 1 : 0;
                for (auto it = m_pool.begin(); n > kMaxSurfaceSamples && it != m_pool.end();) {
                    if (it->surface != nullptr) {
                        evicted.push_back(*it);
                        it = m_pool.erase(it);
                        --n;
                    } else {
                        ++it;
                    }
                }
            }
        }
    }
    m_cv.notify_all();
    release_all(m, evicted);
    return kept;
}

bool MftD3DOutput::zero_copy_desc(const MfTextureDesc& d) {
    // What a texture over the decoder's own surface can be (plan inventory
    // "Zero-copy"): DEFAULT usage, bound at most as DECODER | SHADER_RESOURCE,
    // no sharing or CPU access.
    return d.usage == dx::kUsageDefault && (d.bind_flags & ~(dx::kBindDecoder | dx::kBindShaderResource)) == 0 &&
           d.misc_flags == 0 && d.cpu_access_flags == 0 && d.mip_levels == 1 && d.array_size == 1;
}

u32 MftD3DOutput::make_sample(Marshaler& m, const Picture& p, GuestAddr& sample) {
    sample = 0;
    MfRuntime& rt = m_mgr.runtime();
    if (rt.services.d3d11 == nullptr) return dx::kEUnexpected;
    if (p.pic != nullptr ? !p.pic->image : !p.render_gpu && !p.render_cpu) return dx::kEUnexpected;
    std::lock_guard<std::mutex> dev(m_dev_mu);
    GuestAddr manager = 0;
    u64 handle = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        manager = m_manager;
        handle = m_handle;
        if (manager == 0) return dx::kEUnexpected;
        m_busy = true;  // an attach now retires the handle instead of closing it
    }
    const u64 held = handle;
    const u32 hr = produce(m, p, manager, handle, sample);
    {
        std::lock_guard<std::mutex> lock(m_mu);
        m_busy = false;
        if (handle != held) {
            // Reopened after MF_E_DXGI_NEW_VIDEO_DEVICE (the old one is closed).
            if (m_manager == manager && m_handle == held) {
                m_handle = handle;
                m_reopened = true;
            } else {
                for (auto& r : m_retired)
                    if (r.first == manager && r.second == held) r.second = handle;
            }
        }
    }
    close_retired(m);
    return hr;
}

u32 MftD3DOutput::produce(Marshaler& m, const Picture& p, GuestAddr manager, u64& handle, GuestAddr& sample) {
    MfRuntime& rt = m_mgr.runtime();
    MfD3D11Bridge* bridge = rt.services.d3d11.get();
    // Learn "Supporting Direct3D 11 Video Decoding": the device is used under
    // LockDevice through the decoder's handle; a new device (ResetDevice) is
    // picked up by reopening it.
    const GuestAddr scratch = rt.task_alloc(kMfLockScratchBytes);
    if (scratch == 0) return dx::kEOutOfMemory;
    MfLockedDevice locked;
    u32 hr = mf_lock_held_device(rt, m_mgr.dxgi(), m, manager, handle, scratch, locked);
    rt.task_free(scratch);
    GuestAddr texture = 0;
    const GuestAddr device = hr == dx::kSOk ? bridge->device_of(locked.device) : 0;
    if (hr == dx::kSOk && device == 0) hr = dx::kENoInterface;
    void* surface = p.pic != nullptr ? p.pic->image->native_surface() : nullptr;
    u32 gpu_hr = dx::kSOk;
    bool zero = false;
    std::optional<Pooled> reuse;
    std::vector<Pooled> stale;
    // D1: H.264 outputs are slices of one array the decoder keeps.
    const bool sliced = hr == dx::kSOk && surface != nullptr && p.array_slices != 0;
    Pooled made{};
    GuestAddr stale_array = 0;
    if (sliced) {
        hr = produce_slice(m, p, device, surface, reuse, made, stale, stale_array);
        texture = made.texture;
    } else if (hr == dx::kSOk) {
        const bool uncropped = p.pic != nullptr && p.pic->format.crop_left == 0 && p.pic->format.crop_top == 0;
        if (surface != nullptr && uncropped && zero_copy_desc(p.desc)) {
            const u64 surface_id = p.pic->image->surface_id();
            {
                // A returned sample over this very surface (the host decoder
                // recycled it) is this picture's, as Windows hands a pool
                // texture out again; kept ones of another description or
                // device are let go.
                std::lock_guard<std::mutex> lock(m_mu);
                std::vector<Pooled> keep;
                for (Pooled& e : m_pool) {
                    if (e.surface == nullptr) keep.push_back(e);
                    else if (e.device != device || !(e.desc == p.desc)) stale.push_back(e);
                    else if (!reuse && e.surface == surface && e.surface_id == surface_id) reuse = e;
                    else keep.push_back(e);
                }
                m_pool.swap(keep);
            }
            if (reuse) {
                // The texture keeps the new picture (and so the VideoToolbox frame) alive.
                if (bridge->set_surface_keep_alive(reuse->texture, p.pic->image) == dx::kSOk) {
                    texture = reuse->texture;
                    zero = true;
                    m_zero_copy.fetch_add(1);
                    m_surface_reused.fetch_add(1);
                } else {
                    stale.push_back(*reuse);
                    reuse.reset();
                }
            }
            if (!zero) {
                // The texture keeps the picture (and so the VideoToolbox frame) alive.
                std::shared_ptr<const void> keep = p.pic->image;
                const u32 zh = bridge->create_texture_over_surface(device, p.desc, surface, std::move(keep), texture);
                if (zh == dx::kSOk) {
                    zero = true;
                    m_zero_copy.fetch_add(1);
                }
            }
        }
        if (!zero) {
            {
                // A returned copy target of this description on this device;
                // the others (a format change, a new device) are let go.
                std::lock_guard<std::mutex> lock(m_mu);
                std::vector<Pooled> keep;
                for (Pooled& e : m_pool) {
                    if (e.surface != nullptr) {
                        keep.push_back(e);  // a zero-copy sample: only its surface reuses it
                    } else if (e.desc == p.desc && e.device == device) {
                        if (!reuse) reuse = e;
                        else keep.push_back(e);
                    } else {
                        stale.push_back(e);
                    }
                }
                m_pool.swap(keep);
            }
            if (reuse) texture = reuse->texture;
            else hr = bridge->create_texture(device, p.desc, texture);
            if (hr == dx::kSOk && surface != nullptr) {
                // One GPU copy, no CPU plane copy; the picture stays out of the
                // decoder's pool until the copy has executed.
                hr = bridge->copy_surface_into(surface, p.pic->image, texture);
                if (hr == dx::kSOk) m_copied.fetch_add(1);
            } else if (hr == dx::kSOk && p.pic == nullptr && p.render_gpu &&
                       (gpu_hr = p.render_gpu(m, *bridge, device, texture)) != dx::kEInvalidArg) {
                // Drawn on the GPU into the texture (the Video Processor).
                hr = gpu_hr;
                if (hr == dx::kSOk) m_gpu.fetch_add(1);
            } else if (hr == dx::kSOk) {
                // A picture without a host surface (or one the GPU pass
                // cannot read): rendered on the CPU.
                const u32 bps = p.desc.format == dx::kDxgiFormatP010 ? 2 : 1;
                const u32 pitch = p.cpu_pitch != 0 ? p.cpu_pitch : p.desc.width * bps;
                const u64 bytes = p.cpu_bytes != 0 ? p.cpu_bytes : u64{pitch} * (p.desc.height + p.desc.height / 2);
                const GuestAddr stage = rt.services.heap_alloc ? rt.services.heap_alloc(bytes, 16) : 0;
                hr = stage == 0 ? dx::kEOutOfMemory : p.render_cpu ? p.render_cpu(m, stage, pitch) : dx::kEFail;
                if (hr == dx::kSOk) hr = bridge->write_subresource(texture, 0, stage, pitch);
                if (stage != 0) rt.services.heap_free(stage);
                if (hr == dx::kSOk) m_cpu.fetch_add(1);
            }
        }
    }
    mf_unlock_held_device(rt, m_mgr.dxgi(), m, locked);
    release_all(m, stale);
    if (stale_array != 0) rt.release(m, stale_array);
    if (hr != dx::kSOk) {
        if (reuse) {
            std::vector<Pooled> drop{*reuse};
            release_all(m, drop);
        } else if (!sliced) {
            rt.release(m, texture);
        }
        return hr;
    }

    if (reuse) {
        // The kept sample, as a sample allocator recycles one: no attributes,
        // time, duration or flags; its buffer and texture stay.
        auto obj = m_mgr.samples().find(reuse->sample);
        if (!obj) return dx::kEUnexpected;
        obj->reset_for_reuse(m);
        if (!zero) m_reused.fetch_add(1);  // a copy target (zero copy counts surface_reuses)
        sample = reuse->sample;  // the pool's reference becomes the caller's
        hr = finish_sample(m, p, obj, &*reuse);
        if (hr != dx::kSOk) {
            if (sliced) {
                std::lock_guard<std::mutex> lock(m_mu);
                if (m_array.texture == reuse->texture && reuse->slice < m_array.busy.size())
                    m_array.busy[reuse->slice] = false;
            }
            (void)rt.table.release(m, sample);
            sample = 0;
        }
        return hr;
    }

    // A new tracked sample over one IMFDXGIBuffer (of the slice, for an array).
    const auto free_slice = [&] {
        if (!sliced) return;
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_array.texture == made.texture && made.slice < m_array.busy.size()) m_array.busy[made.slice] = false;
    };
    auto obj = m_mgr.samples().create_tracked_host(m);
    if (!obj) {
        if (!sliced) rt.release(m, texture);
        free_slice();
        return dx::kEOutOfMemory;
    }
    sample = rt.table.primary_cell(*obj);
    GuestAddr buffer = 0;
    hr = mf_create_dxgi_buffer_host(rt, m, texture, sliced ? made.slice : 0, buffer);
    if (!sliced) rt.release(m, texture);  // the buffer holds its own (the array's reference stays here)
    bool returns = false;
    if (hr == dx::kSOk) {
        if (auto b = m_mgr.buffers().find(buffer)) (void)b->set_current_length(b->max_length());
        obj->add_buffer(m, buffer);
        (void)rt.table.release(m, buffer);
        Pooled info = sliced ? Pooled{sample, texture, device, made.desc, made.slice}
                             : Pooled{sample, texture, device, p.desc};
        if (zero) {
            info.surface = surface;
            info.surface_id = p.pic->image->surface_id();
        }
        hr = finish_sample(m, p, obj, &info);
        returns = hr == dx::kSOk;
    }
    if (hr != dx::kSOk) {
        if (!returns) free_slice();
        (void)rt.table.release(m, sample);
        sample = 0;
    }
    return hr;
}

u32 MftD3DOutput::produce_slice(Marshaler& m, const Picture& p, GuestAddr device, void* surface,
                                std::optional<Pooled>& reuse, Pooled& made, std::vector<Pooled>& stale,
                                GuestAddr& stale_array) {
    (void)m;
    MfD3D11Bridge* bridge = m_mgr.runtime().services.d3d11.get();
    MfTextureDesc ad = p.desc;
    ad.array_size = p.array_slices;
    GuestAddr array = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_array.texture != 0 && (m_array.device != device || !(m_array.desc == ad))) {
            // A stream change or a new device: a new array; the old one's
            // outstanding slices keep it through their buffers.
            stale_array = std::exchange(m_array, SliceArray{}).texture;
            std::vector<Pooled> keep;
            for (Pooled& e : m_pool) (e.slice != kWhole ? stale : keep).push_back(e);
            m_pool.swap(keep);
        }
        array = m_array.texture;
    }
    if (array == 0) {
        // "H264 h264_a drain texture: 192x144 fmt=DXGI_FORMAT_NV12 array=23 ...
        // bind=D3D11_BIND_DECODER": the output type's size, the stream
        // attributes' binds and sharing, MaxDpbFrames + 7 slices.
        const u32 hr = bridge->create_texture(device, ad, array);
        if (hr != dx::kSOk) return hr;
        std::lock_guard<std::mutex> lock(m_mu);
        m_array = SliceArray{array, device, ad, std::vector<bool>(ad.array_size, false)};
    }
    u32 slice = kWhole;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        for (u32 i = 0; i < m_array.busy.size(); ++i) {
            if (!m_array.busy[i]) {
                slice = i;
                break;
            }
        }
        // The decoder waits for a slot before it gets here (its cap is never
        // above the slice count), so a full array is a broken invariant.
        if (slice == kWhole) return dx::kEUnexpected;
        m_array.busy[slice] = true;
        for (auto it = m_pool.begin(); it != m_pool.end(); ++it) {
            if (it->texture == array && it->slice == slice) {
                reuse = *it;
                m_pool.erase(it);
                break;
            }
        }
    }
    // One GPU copy into the slice; the picture stays out of the host
    // decoder's pool until it has executed. Not a CPU plane copy.
    const u32 hr = bridge->copy_surface_to_slice(surface, p.pic->image, array, slice);
    if (hr != dx::kSOk) {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_array.texture == array) m_array.busy[slice] = false;
        if (reuse) {
            m_pool.push_back(*reuse);
            reuse.reset();
        }
        return hr;
    }
    made = Pooled{0, array, device, ad, slice};
    m_copied.fetch_add(1);
    m_slice.fetch_add(1);
    return dx::kSOk;
}

u32 MftD3DOutput::finish_sample(Marshaler& m, const Picture& p, const std::shared_ptr<MfSampleObject>& obj,
                                const Pooled* reuse) {
    if (p.time) obj->set_sample_time(*p.time);
    if (p.duration) obj->set_sample_duration(*p.duration);
    for (const auto& [k, v] : p.attributes) obj->attrs.set_u32(m, k, v);
    // Returned to this decoder on the releasing thread when the last
    // reference goes (the owner is host code: no IMFAsyncCallback, no queue).
    std::weak_ptr<MftD3DOutput> weak = shared_from_this();
    std::optional<Pooled> keep;
    if (reuse != nullptr) keep = *reuse;
    const u64 tag = p.tag;
    const u32 hr = obj->set_host_return([weak, keep, tag](Marshaler& m, MfSampleObject& s) {
        auto self = weak.lock();
        return self ? self->returned(m, s, keep ? &*keep : nullptr, tag) : false;
    });
    if (hr != dx::kSOk) return hr;
    std::lock_guard<std::mutex> lock(m_mu);
    ++m_out;
    if (tag != 0) m_out_tags.insert(tag);
    return dx::kSOk;
}

}  // namespace vitreo::winapi::mft
