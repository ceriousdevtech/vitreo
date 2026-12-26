// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d11_map_buffer.cpp
/// @brief The buffer half of ID3D11DeviceContext::Map / Unmap.
///
/// map_buffer and unmap_buffer, and note_uav_buffer_writes, which marks the
/// mappable DEFAULT buffers a draw's or dispatch's UAVs wrote as newer on the
/// GPU.
///
/// Split out of d3d11_context.cpp.

#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/graphics/d3d11/d3d11_buffer_ring.hpp"
#include "winapi/core/com_direct.hpp"
#include "winapi/graphics/d3d11/d3d11_internal.hpp"
#include "winapi/graphics/d3d11/d3d11_switches.hpp"
#include "winapi/graphics/d3d11/d3d11_texel_encode.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/gpu_resource.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <string>
#include <mutex>
#include <set>
#include <vector>

namespace vitreo::winapi::inline d3d11 {

[[gnu::always_inline]] inline u32 D3D11Manager::map_buffer_ring(
    Buffer* buffer, GuestAddr resource, u32 map_type, bool map_waits_for_gpu,
    bool gpu_synchronized, GuestAddr& data, u32& pitch) {
    // (d3d11_buffer_ring.hpp): the guest maps the slice itself.
    Buffer& b = (*buffer);
    if (map_type == D3D11_MAP_WRITE_DISCARD) {
        // Learn (D3D11_MAP_WRITE_DISCARD): the previous contents are
        // undefined and the GPU keeps reading them for work already
        // queued; the memory "might not even be the same for successive
        // calls to Map" (D3D11_USAGE). A slice recorded work may still
        // use is left to it: the buffer moves to a fresh one, or, when
        // the ring has none, waits for that work and keeps the slice. A
        // re-Map while mapped keeps the pointer (a06 "remap while
        // mapped"). Only a queue that shut down fails it.
        if (!b.mapped && b.backend && b.backend->storage_in_use() &&
            !b.ring->discard()) {
            std::fprintf(stderr,
                         "[d3d11] Map buffer=0x%llx bytes=%u WRITE_DISCARD "
                         "-> E_OUTOFMEMORY: the GPU queue shut down\n",
                         static_cast<unsigned long long>(resource),
                         b.desc.byte_width);
            return 0x8007000Eu;
        }
        // Nothing recorded uses the slice mapped now.
        b.gpu_newer = false;
        b.gpu_use_gen = 0;
    } else if (map_waits_for_gpu && gpu_synchronized && b.gpu_newer) {
        // The wait retired the GPU's writes: the slice holds them.
        b.gpu_newer = false;
        ++b.shadow_version;
    }
    data = b.ring->guest();
    pitch = (b.desc.byte_width + 3u) & ~3u;
    const bool was_discard =
        b.mapped && b.mapped_type == D3D11_MAP_WRITE_DISCARD;
    b.mapped = true;
    b.mapped_type = was_discard ? D3D11_MAP_WRITE_DISCARD : map_type;
    d3d11_diag("ID3D11DeviceContext::Map buffer=0x%llx type=%u -> "
               "guest=0x%llx bytes=%u (zero-copy)",
               static_cast<unsigned long long>(resource), map_type,
               static_cast<unsigned long long>(data), b.desc.byte_width);
    return d3d11::S_OK;
}

bool D3D11Manager::map_buffer_place_mapping(Buffer* buffer,
                                            GuestAddr resource) {
    // Whole host pages, host-page aligned: a mapped dynamic buffer is
    // written by the guest every frame, and a host page it only partly
    // fills would route every one of those stores through the checked
    // helper. See round_up_host_page.
    const usize mapped_size = static_cast<usize>(round_up_host_page(
        static_cast<u64>(buffer->desc.byte_width)));
    Error place_error = Error::OutOfMemory;
    GuestAddr address = m_memory.map_first_fit(
        m_next_map_hint.load(std::memory_order_relaxed), mapped_size, MemoryProtection::ReadWrite,
        true, kLinearHostPageSize, &place_error);
    const GuestAddr hint_result = address;
    if (address == 0) {
        address = m_memory.map_first_fit(
            0x10000000ull, mapped_size, MemoryProtection::ReadWrite,
            true, kLinearHostPageSize, &place_error);
    }
    const auto mapped = address == 0
                            ? VoidResult::err(place_error)
                            : VoidResult::ok();
    if (mapped.is_err()) {
        std::fprintf(stderr,
                     "[d3d11] Map buffer=0x%llx bytes=%u -> "
                     "E_OUTOFMEMORY: hint=0x%llx gap_from_hint=0x%llx "
                     "gap=0x%llx map_region=%s\n",
                     static_cast<unsigned long long>(resource),
                     buffer->desc.byte_width,
                     static_cast<unsigned long long>(m_next_map_hint.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(hint_result),
                     static_cast<unsigned long long>(address),
                     error_to_string(mapped.error()));
        return false;
    }
    buffer->mapped_address = address;
    buffer->mapped_size = mapped_size;
    m_next_map_hint.store(address + mapped_size, std::memory_order_relaxed);
    return true;
}

[[gnu::always_inline]] inline u32 D3D11Manager::map_buffer_publish_mapping(
    Buffer* buffer, GuestAddr resource, u32 map_type, bool map_waits_for_gpu,
    bool gpu_synchronized, bool allocated_mapping, GuestAddr& data,
    u32& pitch) {
    // D3D11_MAP_WRITE_DISCARD invalidates the entire previous buffer and
    // returns undefined contents (Microsoft Learn). Do not clear the
    // shadow or copy it into guest memory: dynamic upload rings use this
    // path specifically to avoid preserving old data. Unmap reads the
    // guest's replacement contents and publishes them to the backend.
    // The mapped guest pages persist across Unmap. After each successful
    // Unmap they already contain the current shadow bytes, so copying a
    // large dynamic buffer back into those pages on every
    // WRITE_NO_OVERWRITE map is redundant. Seed only a newly allocated
    // mapping (for example when the resource had initial data).
    // A read of GPU-written contents: the wait above retired the work
    // that wrote it, so pull the buffer back into the shadow -- and into
    // the mapped pages, which otherwise keep the last CPU-side bytes.
    // So does a write-only map: its unwritten bytes must stay what the GPU
    // left (measured "exposed words"), and Unmap publishes only the bytes
    // that differ from the shadow -- which must therefore be current.
    bool refreshed = false;
    if (map_waits_for_gpu && map_type != D3D11_MAP_WRITE_DISCARD &&
        buffer->gpu_newer && buffer->backend) {
        if (gpu_synchronized &&
            buffer->backend->read(0, buffer->shadow.data(),
                                         buffer->shadow.size())) {
            buffer->gpu_newer = false;
            ++buffer->shadow_version;
            refreshed = true;
        } else {
            d3d11_diag("ID3D11DeviceContext::Map buffer=0x%llx: GPU "
                       "contents could not be read back; the CPU copy "
                       "is stale",
                       static_cast<unsigned long long>(resource));
        }
    }
    const bool expose_previous_contents =
        (allocated_mapping || refreshed ||
         buffer->mapped_pages_version !=
             buffer->shadow_version) &&
        map_type != D3D11_MAP_WRITE_DISCARD;
    // D3D11_MAPPED_SUBRESOURCE for a buffer: Learn calls both pitches the
    // "physical size (in bytes) of the data". Measured on Windows for
    // every usage and bind class, x86 and x64
    // (d3d11_buffer_map_pitch_probe.expected): RowPitch == DepthPitch ==
    // ByteWidth rounded up to 4 (6 -> 8, 1001 -> 1004). Callers check
    // RowPitch >= the bytes they write; UE's D3D11 RHI asserts on it.
    const u32 buffer_pitch =
        (buffer->desc.byte_width + 3u) & ~3u;
    if (expose_previous_contents &&
        m_memory.write_bytes(
            buffer->mapped_address,
            buffer->shadow.data(),
            buffer->shadow.size()).is_err()) {
        return d3d11::E_INVALIDARG;
    }
    if (expose_previous_contents) {
        buffer->mapped_pages_version = buffer->shadow_version;
    }
    data = buffer->mapped_address;
    pitch = buffer_pitch;
    // Measured (a06 probe M7): a Map of a buffer that is already mapped
    // succeeds with the same pointer. A DISCARD stays in force for the
    // one Unmap that publishes both.
    const bool was_discard =
        buffer->mapped &&
        buffer->mapped_type == D3D11_MAP_WRITE_DISCARD;
    buffer->mapped = true;
    buffer->mapped_type =
        was_discard ? D3D11_MAP_WRITE_DISCARD : map_type;
    d3d11_diag(
        "ID3D11DeviceContext::Map buffer=0x%llx "
        "type=%u -> guest=0x%llx bytes=%u",
        static_cast<unsigned long long>(resource), map_type,
        static_cast<unsigned long long>(
            buffer->mapped_address),
        buffer->desc.byte_width);
    return d3d11::S_OK;
}

// ID3D11DeviceContext::Map of a buffer, shared with the IDXGISurface facet a
// buffer answers. Returns the HRESULT; on S_OK @p data is the CPU view and
// @p pitch both of D3D11_MAPPED_SUBRESOURCE's pitches.
u32 D3D11Manager::map_buffer(GuestAddr resource, u32 subresource,
                             u32 map_type, u32 map_flags,
                             GuestAddr context_owner, GuestAddr& data,
                             u32& pitch) {
    auto buffer = m_buffers.find_live(resource);
    const bool staging =
        buffer != nullptr &&
        buffer->desc.usage == D3D11_USAGE_STAGING;
    const bool dynamic =
        buffer != nullptr &&
        buffer->desc.usage == D3D11_USAGE_DYNAMIC;
    const u32 cpu = buffer != nullptr
                        ? buffer->desc.cpu_access_flags
                        : 0;
    const bool staging_map_ok =
        staging &&
        ((map_type == D3D11_MAP_READ &&
          (cpu & D3D11_CPU_ACCESS_READ) != 0) ||
         (map_type == D3D11_MAP_WRITE &&
          (cpu & D3D11_CPU_ACCESS_WRITE) != 0) ||
         (map_type == D3D11_MAP_READ_WRITE &&
          (cpu & D3D11_CPU_ACCESS_READ) != 0 &&
          (cpu & D3D11_CPU_ACCESS_WRITE) != 0));
    // Learn (D3D11_MAP): "The Direct3D 11.1 runtime ... enables mapping
    // dynamic constant buffers and shader resource views (SRVs) of dynamic
    // buffers with D3D11_MAP_WRITE_NO_OVERWRITE" on a device reporting
    // MapNoOverwriteOnDynamicConstantBuffer / MapNoOverwriteOnDynamicBufferSRV,
    // which this one does -- so every dynamic buffer (vertex, index,
    // constant, SRV: the binds DYNAMIC allows) takes it, as measured on a
    // first map with no DISCARD before it (d3d11_fl111_probe "nooverwrite").
    // Unmap writes only the changed bytes in place (MetalBuffer::update): the
    // application promised the GPU is not reading them.
    const bool dynamic_map_ok =
        dynamic &&
        cpu == D3D11_CPU_ACCESS_WRITE &&
        (map_type == D3D11_MAP_WRITE_DISCARD ||
         map_type == D3D11_MAP_WRITE_NO_OVERWRITE);
    // MapOnDefaultBuffers (Learn D3D11_FEATURE_DATA_D3D11_OPTIONS1): a
    // DEFAULT buffer created with CPU access. Measured (d3d11_capsmall_probe
    // "mapdef"): READ needs CPU_ACCESS_READ; WRITE and WRITE_NO_OVERWRITE
    // CPU_ACCESS_WRITE; READ_WRITE both; WRITE_DISCARD never; DO_NOT_WAIT
    // accompanies any of them; the mapping is the buffer's own memory, so
    // every map shows the current contents.
    const bool default_map_ok =
        buffer != nullptr &&
        buffer->desc.usage == D3D11_USAGE_DEFAULT && cpu != 0 &&
        ((map_type == D3D11_MAP_READ && (cpu & D3D11_CPU_ACCESS_READ) != 0) ||
         ((map_type == D3D11_MAP_WRITE ||
           map_type == D3D11_MAP_WRITE_NO_OVERWRITE) &&
          (cpu & D3D11_CPU_ACCESS_WRITE) != 0) ||
         (map_type == D3D11_MAP_READ_WRITE &&
          cpu == (D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE)));
    // Learn (D3D11_MAP_FLAG): DO_NOT_WAIT is the one flag, and it
    // cannot accompany WRITE_DISCARD or WRITE_NO_OVERWRITE -- but a
    // mappable DEFAULT buffer takes it with WRITE_NO_OVERWRITE (measured).
    // Waiting is always a valid outcome of it (the GPU may simply be done),
    // so it changes nothing here.
    const bool flags_ok =
        map_flags == 0 ||
        (map_flags == D3D11_MAP_FLAG_DO_NOT_WAIT &&
         map_type != D3D11_MAP_WRITE_DISCARD &&
         (map_type != D3D11_MAP_WRITE_NO_OVERWRITE || default_map_ok));
    if (buffer == nullptr ||
        buffer->device_owner != context_owner ||
        subresource != 0 || !flags_ok ||
        (!staging_map_ok && !dynamic_map_ok && !default_map_ok)) {
        // Say which condition rejected it. "invalid" alone forces a whole
        // extra run to narrow down, and a Map failure on a constant buffer
        // is fatal to UE, so each retry costs a full application launch.
        d3d11_diag(
            "ID3D11DeviceContext::Map invalid buffer=0x%llx sub=%u "
            "type=%u flags=0x%x known=%d owner_ok=%d usage=%u cpu=0x%x "
            "bind=0x%x already_mapped=%d",
            static_cast<unsigned long long>(resource), subresource,
            map_type, map_flags, buffer != nullptr,
            buffer != nullptr &&
                buffer->device_owner == context_owner,
            buffer != nullptr ? buffer->desc.usage : 0u,
            buffer != nullptr
                ? buffer->desc.cpu_access_flags : 0u,
            buffer != nullptr ? buffer->desc.bind_flags : 0u,
            buffer != nullptr && buffer->mapped);
        return d3d11::E_INVALIDARG;
    }
    // Measured (d3d11_share_ers_probe "BUF STAGING SH map="): a STAGING
    // buffer opened from a shared handle does not Map (E_OUTOFMEMORY); only
    // its creator maps the shared memory.
    if (staging && buffer->shared_opening) {
        return d3d11::E_OUTOFMEMORY;
    }

    // Learn (ID3D11DeviceContext::Map, D3D11_MAP_FLAG): Map blocks until
    // the GPU is done with the resource, and with DO_NOT_WAIT returns
    // DXGI_ERROR_WAS_STILL_DRAWING instead while that work is pending.
    // "That work" is the last submission that copied into or out of this
    // buffer (note_gpu_use) -- never the rest of the frame queued after
    // it. Waiting for the whole queue here made every UE readback
    // serialize the render thread with the GPU. WRITE_DISCARD and
    // WRITE_NO_OVERWRITE promise not to touch in-use data and never wait.
    // A use the backend could not place on its timeline falls back to a
    // full wait, and DO_NOT_WAIT cannot poll it, so it waits (a valid
    // outcome of DO_NOT_WAIT: the GPU may simply be done).
    // A mappable DEFAULT buffer the GPU has written (a UAV, a copy, a clear)
    // is the one exception: its mapping must show those writes -- WARP maps
    // the buffer's own memory -- so even WRITE_NO_OVERWRITE waits for them
    // then (a wait is a valid outcome of any Map).
    // A zero-copy (ring) buffer's mapping IS its GPU storage, so a
    // WRITE_NO_OVERWRITE after a GPU write into it (a copy, Learn
    // D3D11_USAGE: "copy data between two resources of the same usage")
    // must show that write: it waits for it, as a mappable DEFAULT buffer's
    // does.
    const bool ring = buffer->ring != nullptr;
    const bool map_waits_for_gpu =
        map_type == D3D11_MAP_READ || map_type == D3D11_MAP_READ_WRITE ||
        map_type == D3D11_MAP_WRITE ||
        (default_map_ok && buffer->gpu_newer) ||
        (ring && dynamic && map_type == D3D11_MAP_WRITE_NO_OVERWRITE &&
         buffer->gpu_newer);
    // A shared buffer's memory is written by other devices and processes
    // too: what they published is complete, and its contents are the
    // backend's, not this opening's shadow.
    if (map_waits_for_gpu && buffer->backend &&
        buffer->backend->shared_handle() != 0) {
        m_backend.acquire_shared_writes();
        buffer->gpu_newer = true;
        if (buffer->gpu_use_gen == 0) {
            buffer->gpu_use_gen = kGpuUseUntracked;
        }
    }
    bool gpu_synchronized = true;
    const u64 use_gen = buffer->gpu_use_gen;
    if (map_waits_for_gpu && use_gen != 0) {
        const bool untracked = use_gen == kGpuUseUntracked;
        if (!untracked && !m_backend.generation_complete(use_gen)) {
            if (map_flags == D3D11_MAP_FLAG_DO_NOT_WAIT) {
                // Hand over a recording that still holds the work, so a
                // caller polling with DO_NOT_WAIT sees it retire.
                if (use_gen >= m_backend.recording_generation()) {
                    (void)m_backend.flush_completion();
                }
                return kDxgiErrorWasStillDrawing;
            }
            gpu_synchronized = m_backend.wait_generation(use_gen);
        } else if (untracked) {
            gpu_synchronized = m_backend.wait_idle();
        }
        if (gpu_synchronized) buffer->gpu_use_gen = 0;
    }

    if (ring) {
        return map_buffer_ring(buffer, resource, map_type, map_waits_for_gpu,
                               gpu_synchronized, data, pitch);
    }

    bool allocated_mapping = false;
    if (buffer->mapped_address == 0) {
        if (!map_buffer_place_mapping(buffer, resource)) return 0x8007000Eu;
        allocated_mapping = true;
    }

    return map_buffer_publish_mapping(buffer, resource, map_type,
                                      map_waits_for_gpu, gpu_synchronized,
                                      allocated_mapping, data, pitch);
}

// -----------------------------------------------------------------------------
// The immediate context's CS worker (d3d11_cs_thread.cpp): Map and Unmap of a
// ring buffer stay on the calling thread, and what the worker must see in
// call order -- the rename, the mapping state -- is recorded for it.
// -----------------------------------------------------------------------------

bool D3D11Manager::cs_map_ring(Marshaler& m, GuestAddr self,
                               DeferredRecording& chunk) {
    // Map(pResource, Subresource, MapType, MapFlags, pMappedResource).
    const GuestAddr resource = m.arg_ptr(1);
    const u32 subresource = static_cast<u32>(m.arg(2));
    const u32 map_type = static_cast<u32>(m.arg(3));
    const u32 map_flags = static_cast<u32>(m.arg(4));
    const GuestAddr mapped_out = m.arg_ptr(5);
    if (mapped_out == 0 || subresource != 0 || map_flags != 0 ||
        (map_type != D3D11_MAP_WRITE_DISCARD &&
         map_type != D3D11_MAP_WRITE_NO_OVERWRITE)) {
        return false;
    }
    Buffer* const buffer = m_buffers.find_live(resource);
    // map_buffer's dynamic_map_ok, for a ring buffer of this device. Every
    // other case -- the errors included -- drains and runs map_buffer.
    if (buffer == nullptr || !buffer->ring || buffer->backend == nullptr ||
        buffer->desc.usage != D3D11_USAGE_DYNAMIC ||
        buffer->desc.cpu_access_flags != D3D11_CPU_ACCESS_WRITE) {
        return false;
    }
    const auto interface = m_interfaces.find(self);
    if (interface == m_interfaces.end() ||
        buffer->device_owner != interface->second.owner) {
        return false;
    }
    Buffer::CsMapping& api = buffer->cs_mapping;
    // A Map of a mapped buffer keeps its pointer (a06 "remap while
    // mapped"): rare, and map_buffer_ring has the rules.
    if (api.mapped) return false;
    GuestAddr data = 0;
    RecordedCall call{};
    if (map_type == D3D11_MAP_WRITE_DISCARD) {
        // Learn (D3D11_MAP_WRITE_DISCARD): the previous contents are
        // undefined and queued work keeps reading them -- so a fresh slice,
        // always: whether queued calls read the current one is not known
        // until they run.
        D3D11RingLease::PreparedSlice fresh{};
        if (!buffer->ring->cs_prepare(fresh)) return false;
        data = fresh.guest;
        call.slot = kCsRetarget;
        call.arg_count = 5;
        call.args = {resource,
                     reinterpret_cast<u64>(fresh.slab),
                     reinterpret_cast<u64>(fresh.large),
                     static_cast<u64>(fresh.offset),
                     fresh.guest};
        api.guest = fresh.guest;
        api.gpu_write_queued = false;
    } else {
        // WRITE_NO_OVERWRITE: the slice the last DISCARD handed out. A GPU
        // write into the buffer may be queued (it must show), or the slice
        // is unknown: drain.
        if (api.guest == 0 || api.gpu_write_queued || m_cs_list_queued) {
            return false;
        }
        data = api.guest;
        call.slot = kCsMapState;
        call.arg_count = 3;
        call.args = {resource, 1u, map_type};
    }
    // D3D11_MAPPED_SUBRESOURCE: RowPitch == DepthPitch == ByteWidth rounded
    // up to 4 (measured, d3d11_buffer_map_pitch_probe.expected).
    const u32 pitch = (buffer->desc.byte_width + 3u) & ~3u;
    const usize pointer_size = m_is_64bit ? 8u : 4u;
    if (!write_pointer(mapped_out, data) ||
        m_memory.write_u32(mapped_out + pointer_size, pitch).is_err() ||
        m_memory.write_u32(mapped_out + pointer_size + 4u, pitch).is_err()) {
        // The output is unwritable: map_buffer answers it (E_INVALIDARG).
        // A prepared slice returns to the ring through an immediate
        // install-and-discard: record nothing, drain, and run map_buffer,
        // which renames again. Simplest exact answer: install it now.
        if (call.slot == kCsRetarget) {
            hold_recorded_object(chunk, resource);
            chunk.calls.push_back(call);
            api.guest = 0;
        }
        return false;
    }
    hold_recorded_object(chunk, resource);
    chunk.calls.push_back(call);
    api.mapped = true;
    api.mapped_type = map_type;
    m.set_return(d3d11::S_OK);
    return true;
}

bool D3D11Manager::cs_unmap_ring(Marshaler& m, DeferredRecording& chunk) {
    // Unmap(pResource, Subresource).
    const GuestAddr resource = m.arg_ptr(1);
    const u32 subresource = static_cast<u32>(m.arg(2));
    Buffer* const buffer = m_buffers.find_live(resource);
    if (buffer == nullptr || !buffer->ring || subresource != 0 ||
        !buffer->cs_mapping.mapped) {
        return false;
    }
    buffer->cs_mapping.mapped = false;
    buffer->cs_mapping.mapped_type = 0;
    RecordedCall call{};
    call.slot = kCsMapState;
    call.arg_count = 3;
    call.args = {resource, 0u, 0u};
    hold_recorded_object(chunk, resource);
    chunk.calls.push_back(call);
    m.set_return(0);
    return true;
}

void D3D11Manager::cs_replay_buffer_op(const RecordedCall& call) {
    Buffer* const buffer =
        m_buffers.find_live(static_cast<GuestAddr>(call.args[0]));
    if (buffer == nullptr || !buffer->ring) return;
    Buffer& b = *buffer;
    if (call.slot == kCsRetarget) {
        // map_buffer_ring's WRITE_DISCARD, at its place in the stream: the
        // slice the guest was handed is installed, and nothing recorded
        // after this point uses the old one.
        const D3D11RingLease::PreparedSlice fresh{
            reinterpret_cast<const void*>(call.args[1]),
            reinterpret_cast<const void*>(call.args[2]),
            static_cast<usize>(call.args[3]),
            static_cast<GuestAddr>(call.args[4])};
        (void)b.ring->cs_commit(fresh);
        b.gpu_newer = false;
        b.gpu_use_gen = 0;
        b.mapped = true;
        b.mapped_type = D3D11_MAP_WRITE_DISCARD;
        return;
    }
    // kCsMapState.
    if (call.args[1] != 0) {
        b.mapped = true;
        b.mapped_type = static_cast<u32>(call.args[2]);
        return;
    }
    // unmap_buffer's ring path: the guest wrote the GPU's storage itself.
    ++b.shadow_version;
    b.mapped_pages_version = b.shadow_version;
    b.mapped = false;
    b.mapped_type = 0;
}

void D3D11Manager::cs_sync_mapping(GuestAddr resource) {
    Buffer* const buffer = m_buffers.find_live(resource);
    if (buffer == nullptr || !buffer->ring) return;
    Buffer::CsMapping& api = buffer->cs_mapping;
    api.mapped = buffer->mapped;
    api.mapped_type = buffer->mapped_type;
    api.guest = buffer->ring->guest();
    api.gpu_write_queued = false;
}

GuestAddr D3D11Ws6TestPeer::guest(const D3D11Manager& manager,
                                  GuestAddr resource) {
    const auto buffer = manager.m_buffers.find_live(resource);
    return buffer != nullptr && buffer->ring
               ? buffer->ring->guest()
               : 0;
}

std::shared_ptr<D3D11BufferRing> D3D11Ws6TestPeer::ring(
    const D3D11Manager& manager) {
    return manager.m_buffer_ring;
}

u64 D3D11Ws6TestPeer::waits(const D3D11Manager& manager) {
    return manager.m_buffer_ring ? manager.m_buffer_ring->stats().waits : 0;
}

void D3D11Manager::note_uav_buffer_writes(GuestAddr context, bool compute) {
    const auto state = m_context_states.find(context);
    if (state == m_context_states.end()) return;
    const auto note = [&](GuestAddr view_address) {
        if (view_address == 0) return;
        const auto view = m_unordered_access_views.find_live(view_address);
        if (view == nullptr || view->buffer == 0) {
            return;
        }
        const auto buffer = m_buffers.find_live(view->buffer);
        if (buffer == nullptr ||
            buffer->desc.usage != D3D11_USAGE_DEFAULT ||
            buffer->desc.cpu_access_flags == 0) {
            return;
        }
        buffer->gpu_newer = true;
        note_gpu_use((*buffer));
    };
    if (compute) {
        for (const GuestAddr view :
             state->second.compute_unordered_access_views) {
            note(view);
        }
    } else {
        for (const GuestAddr view :
             state->second.output_merger_unordered_access_views) {
            note(view);
        }
    }
}

// ID3D11DeviceContext::Unmap of a buffer (see map_buffer).
void D3D11Manager::unmap_buffer(GuestAddr resource, u32 subresource) {
    auto buffer = m_buffers.find_live(resource);
    if (buffer == nullptr || subresource != 0 ||
        !buffer->mapped) {
        d3d11_diag(
            "ID3D11DeviceContext::Unmap invalid "
            "resource=0x%llx subresource=%u",
            static_cast<unsigned long long>(resource), subresource);
        return;
    }
    if (buffer->ring) {
        // The guest wrote the GPU's storage itself; nothing to diff or
        // publish. The CPU view changed.
        ++buffer->shadow_version;
        buffer->mapped_pages_version = buffer->shadow_version;
        buffer->mapped = false;
        buffer->mapped_type = 0;
        d3d11_diag("ID3D11DeviceContext::Unmap buffer=0x%llx bytes=%u -> "
                   "zero-copy",
                   static_cast<unsigned long long>(resource),
                   buffer->desc.byte_width);
        return;
    }
    static const bool timing_enabled =
        switches::d3d11::d3d11_unmap_timing.enabled();
    const auto timing_start = timing_enabled ? std::chrono::steady_clock::now()
                                            : std::chrono::steady_clock::time_point{};
    const u32 mapped_type = buffer->mapped_type;
    const usize byte_width = buffer->shadow.size();
    const u8* mapped = m_memory.host_ptr(
        buffer->mapped_address, byte_width);
    bool read = mapped != nullptr;
    if (!read) {
        // A protection split may prevent a contiguous host view even
        // though the complete guest range remains readable.
        buffer->map_readback.resize(byte_width);
        read = m_memory.read_bytes(
            buffer->mapped_address,
            buffer->map_readback.data(), byte_width).is_ok();
        if (read) mapped = buffer->map_readback.data();
    }
    bool updated = read && buffer->backend != nullptr;
    const bool discard =
        buffer->mapped_type == D3D11_MAP_WRITE_DISCARD;
    // A mappable DEFAULT buffer mapped READ_WRITE / WRITE: Map did not wait
    // for the draws and dispatches still READING it (only for its writers),
    // so its new bytes go in ordered like UpdateSubresource's -- the backend
    // renames, keeping every other byte, or queues a copy -- never in place
    // under that work. One span, first to last changed byte.
    const bool ordered_default =
        buffer->desc.usage == D3D11_USAGE_DEFAULT &&
        buffer->mapped_type != D3D11_MAP_WRITE_NO_OVERWRITE;
    if (updated && discard) {
        updated = buffer->backend->update(
            0, mapped, byte_width, ::vitreo::graphics::BufferWrite::Discard);
    } else if (updated && ordered_default) {
        usize first = 0;
        while (first < byte_width &&
               buffer->shadow[first] == mapped[first]) {
            ++first;
        }
        usize last = byte_width;
        while (last > first && buffer->shadow[last - 1] == mapped[last - 1]) {
            --last;
        }
        if (first < last) {
            updated = buffer->backend->update(
                first, mapped + first, last - first,
                ::vitreo::graphics::BufferWrite::Ordered);
            if (updated) {
                std::memcpy(buffer->shadow.data() + first,
                            mapped + first, last - first);
            }
        }
    } else if (updated) {
        // WRITE_NO_OVERWRITE goes in place by the application's promise; a
        // STAGING buffer's WRITE / READ_WRITE (Map waited for its copies) is
        // ordered like any plain write.
        const ::vitreo::graphics::BufferWrite mode =
            mapped_type == D3D11_MAP_WRITE_NO_OVERWRITE
                ? ::vitreo::graphics::BufferWrite::NoOverwrite
                : ::vitreo::graphics::BufferWrite::Ordered;
        static const bool wide_compare =
            switches::d3d11::d3d11_wide_compare.enabled();
        usize offset = 0;
        while (offset < buffer->shadow.size()) {
            // NO_OVERWRITE often changes only a small part of a large
            // buffer. Skip equal spans with the platform's vectorized
            // comparison, then retain exact byte-granular dirty ranges:
            // uploading unchanged bytes could touch in-flight GPU data.
            for (const usize compare_span :
                 {wide_compare ? usize{65536} : usize{4096}, usize{256}}) {
                while (buffer->shadow.size() - offset >= compare_span &&
                       std::memcmp(buffer->shadow.data() + offset,
                                   mapped + offset, compare_span) == 0) {
                    offset += compare_span;
                }
            }
            while (offset < buffer->shadow.size() &&
                   buffer->shadow[offset] ==
                      mapped[offset]) {
                ++offset;
            }
            const usize first = offset;
            while (offset < buffer->shadow.size() &&
                   buffer->shadow[offset] !=
                      mapped[offset]) {
                ++offset;
            }
            if (first != offset) {
                updated = buffer->backend->update(
                    first, mapped + first, offset - first, mode);
                std::memcpy(buffer->shadow.data() + first,
                            mapped + first, offset - first);
                if (!updated) break;
            }
        }
    }
    if (read && (!updated || discard)) {
        std::memcpy(buffer->shadow.data(), mapped, byte_width);
    }
    if (read) {
        ++buffer->shadow_version;
        buffer->mapped_pages_version = buffer->shadow_version;
    }
    buffer->mapped = false;
    buffer->mapped_type = 0;
    const char* unmap_status = "failed";
    if (buffer->desc.usage == D3D11_USAGE_STAGING) {
        unmap_status = read ? "ok" : "failed";
    } else if (updated) {
        unmap_status = "updated";
    }
    d3d11_diag(
        "ID3D11DeviceContext::Unmap buffer=0x%llx bytes=%u -> %s",
        static_cast<unsigned long long>(resource),
        buffer->desc.byte_width, unmap_status);
    if (timing_enabled) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - timing_start).count();
        static std::atomic<u32> reports{0};
        if (elapsed >= 100 && reports.fetch_add(1, std::memory_order_relaxed) < 64) {
            std::fprintf(stderr,
                "[d3d11-unmap-time] pid=%d type=%u bytes=%zu us=%lld status=%s\n",
                static_cast<int>(::getpid()), mapped_type, byte_width,
                static_cast<long long>(elapsed), unmap_status);
        }
    }
}

} // namespace vitreo::winapi::d3d11
