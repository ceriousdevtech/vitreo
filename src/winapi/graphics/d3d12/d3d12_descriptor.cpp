// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_descriptor.cpp
/// @brief ID3D12DescriptorHeap, the Create*View / CreateSampler family and
/// CopyDescriptors.
///
/// A descriptor heap is a host array of records; its CPU
/// handles are addresses in a reserved guest range nothing is mapped at (a
/// guest that dereferences one faults at the mistake), and every heap has a
/// parallel range of GPU handles (WARP answers a non-zero GPU start even for a
/// heap that is not shader visible, d12core_facts_probe descriptor_heap).
/// Create*View writes a record. Ordinary texture SRVs can carry a prepared
/// native view for replay to install when it reads the current record.

#include "winapi/graphics/d3d12/d3d12_internal.hpp"
#include "winapi/graphics/common/d3d_sampler.hpp"
#include "graphics/shaders/compile_profile.hpp"
#include "graphics/shaders/minmax_reduction.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <mutex>
#include <span>
#include <thread>
#include "core/memory/guest_memory.hpp"

namespace vitreo::winapi::inline d3d12 {
namespace {

// A default (null-description) view's dimension is spelled with the SRV
// values; the RTV and UAV enums number the shared texture dimensions alike.
static_assert(D3D12_SRV_DIMENSION_TEXTURE1D == D3D12_RTV_DIMENSION_TEXTURE1D &&
              D3D12_SRV_DIMENSION_TEXTURE1D == D3D12_UAV_DIMENSION_TEXTURE1D &&
              D3D12_SRV_DIMENSION_TEXTURE2DARRAY ==
                  D3D12_RTV_DIMENSION_TEXTURE2DARRAY &&
              D3D12_SRV_DIMENSION_TEXTURE2DARRAY ==
                  D3D12_UAV_DIMENSION_TEXTURE2DARRAY &&
              D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY ==
                  D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY &&
              D3D12_SRV_DIMENSION_TEXTURE3D == D3D12_RTV_DIMENSION_TEXTURE3D &&
              D3D12_SRV_DIMENSION_TEXTURE3D == D3D12_UAV_DIMENSION_TEXTURE3D);

constexpr GuestAddr DESCRIPTOR_RANGE_HINT = 0x70000000ull;
/// Heaps' ranges begin on, and reserve multiples of, 64 KB.
constexpr u32 DESCRIPTOR_PART_SHIFT = 16u;

[[nodiscard]] u32 heap_type_for(DescriptorType type) {
    switch (type) {
    case DescriptorType::Cbv:
    case DescriptorType::Srv:
    case DescriptorType::Uav:
        return D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    case DescriptorType::Sampler:
        return D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    case DescriptorType::Rtv:
        return D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    case DescriptorType::Dsv:
        return D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    case DescriptorType::None:
        break;
    }
    return D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES;
}

/// One poll of a word another core is about to change.
void spin_pause() {
#if defined(__aarch64__)
    __asm__ __volatile__("isb");
#endif
}

}  // namespace

void DescriptorHeap::note_window_shape(const HeapWindowMirror* mirror) {
    const bool ready = mirror != nullptr && mirror->table && mirror->side;
    std::lock_guard hold(window_shape_mutex);
    window_shape = ready ? WindowShape{mirror->table.get(), mirror->side->buffer(), mirror->regions}
                         : WindowShape{};
}

void DescriptorRecords::allocate(usize count) {
    m_records.reset(static_cast<Descriptor*>(std::calloc(std::max<usize>(count, 1), sizeof(Descriptor))));
    if (m_records == nullptr) std::abort();
    m_count = count;
}

void DescriptorHeap::set_slot_count(usize count) {
    records.allocate(count);
    slot_groups = std::vector<DescriptorSlotGroup>(count / DescriptorSlotGroup::kSlots + 1u);
    written_groups = std::vector<std::atomic<u64>>(slot_groups.size() / 64u + 1u);
    gpu_written = std::vector<std::atomic<u64>>(slot_groups.size());
}

void DescriptorSlotGroup::hold_contended(u64 slots, u64 before) {
    for (u32 polls = 0;;) {
        // Give back the slots this took, so that two threads whose ranges
        // overlap cannot each keep what the other needs.
        held.fetch_and(~(slots & ~before), std::memory_order_relaxed);
        while ((held.load(std::memory_order_relaxed) & slots) != 0) {
            if (++polls < 256u) {
                spin_pause();
            } else {
                // The holder is not running.
                std::this_thread::sleep_for(std::chrono::microseconds(20));
            }
        }
        before = held.fetch_or(slots, std::memory_order_acquire);
        if ((before & slots) == 0) return;
    }
}

void DescriptorHeap::write(Descriptor* first, const Descriptor* values, usize count) {
    write_each(first, count, [values](usize k) -> const Descriptor& { return values[k]; });
}

template <typename Value>
void DescriptorHeap::write_each(Descriptor* first, usize count, const Value& value_of) {
    const usize at = static_cast<usize>(first - records.data());
    const u8 checks = m_repeat_checks.load(std::memory_order_relaxed);
    const auto identical_binding = [&](const Descriptor& value, const Descriptor& previous) {
        const bool prepared = (checks & kRepeatPrepared) != 0 && value.prepared_texture &&
            value.resource == previous.resource && value.resource_serial == previous.resource_serial &&
            value.prepared_texture.texture == previous.prepared_texture.texture &&
            value.prepared_texture.gpu_resource_id == previous.prepared_texture.gpu_resource_id;
        return prepared || ((checks & kRepeatBuffer) != 0 && value.identical_buffer_srv(previous));
    };
    constexpr usize kGroup = DescriptorSlotGroup::kSlots;
    for (usize done = 0; done < count;) {
        const usize begin = at + done;
        const usize run = std::min(count - done, kGroup - begin % kGroup);
        const u64 slots = DescriptorSlotGroup::mask(begin, run);
        DescriptorSlotGroup& group = slot_group(begin);
        u64 repeated = 0;
        u64 misplaced = 0;
        std::array<u64, kTypedClasses> untextured{};
        u64 reaching = 0;
        group.hold(slots);
        for (usize k = 0; k < run; ++k) {
            const Descriptor& value = value_of(done + k);
            Descriptor& record = first[done + k];
            const u64 bit = u64{1} << ((begin + k) % kGroup);
            if (checks != 0 && identical_binding(value, record)) repeated |= bit;
            // Which slots a (0,0,0,1) border needs the blend for
            // (Replayer::stage_reads_misplaced_alpha).
            if (value.misplaces_border_alpha()) misplaced |= bit;
            // Which slots a vertex shader's record cannot name
            // (Replayer::vertex_program).
            if (value.untextured != 0) [[unlikely]] {
                for (u32 c = 0; c < kTypedClasses; ++c) {
                    if (((value.untextured >> c) & 1u) != 0) untextured[c] |= bit;
                }
            }
            if (value.reaches_gpu_writes()) reaching |= bit;
            record = value;
        }
        // The holder alone changes its slots' bits.
        const u64 before = group.misplaced_alpha.load(std::memory_order_relaxed) & slots;
        if (before != misplaced) [[unlikely]] {
            group.misplaced_alpha.fetch_xor(before ^ misplaced, std::memory_order_relaxed);
            misplaced_alpha_count.fetch_add(
                static_cast<u32>(std::popcount(misplaced)) - static_cast<u32>(std::popcount(before)),
                std::memory_order_relaxed);
        }
        for (u32 c = 0; c < kTypedClasses; ++c) {
            const u64 had = group.untextured[c].load(std::memory_order_relaxed) & slots;
            if (had != untextured[c]) [[unlikely]] {
                group.untextured[c].fetch_xor(had ^ untextured[c], std::memory_order_relaxed);
            }
        }
        // Whoever reads the new records as array views says so again.
        if ((group.array_read.load(std::memory_order_relaxed) & slots) != 0) [[unlikely]] {
            group.array_read.fetch_and(~slots, std::memory_order_relaxed);
        }
        auto& marked = gpu_written[begin / kGroup];
        const u64 stale = (marked.load(std::memory_order_relaxed) & slots) ^ reaching;
        if (stale != 0) marked.fetch_xor(stale, std::memory_order_relaxed);
        if (group.writes.fetch_add(1, std::memory_order_relaxed) == ~0u) [[unlikely]] {
            group.writes.fetch_add(1, std::memory_order_relaxed);
        }
        group.release(slots);
        // After the record, for a sync that takes the bits before it reads
        // the record; `changed` before `written`, so that a slot taken as
        // written is never taken for a repeat it is not.
        if (repeated != slots) {
            group.changed.fetch_or(slots & ~repeated, std::memory_order_release);
        }
        note_written(begin / kGroup, slots);
        done += run;
    }
    end_watches();
}

void DescriptorHeap::note_written(usize group, u64 slots) {
    slot_groups[group].written.fetch_or(slots, std::memory_order_seq_cst);
    auto& groups = written_groups[group / 64u];
    const u64 group_bit = u64{1} << (group % 64u);
    // Every writer checks, not only the one that found the group clean:
    // that one may not have come this far when this call returns.
    if ((groups.load(std::memory_order_seq_cst) & group_bit) == 0) {
        groups.fetch_or(group_bit, std::memory_order_seq_cst);
    }
}

void DescriptorHeap::end_watches() {
    // One that comes later than this load is followed by a sync (or a read of
    // the records) that finds the slots written, so there is nothing to tell it.
    u64 seen = m_generation.load(std::memory_order_seq_cst);
    while ((seen & 1u) != 0 &&
           !m_generation.compare_exchange_weak(seen, seen + 1u, std::memory_order_seq_cst)) {
    }
}

void DescriptorHeap::reach_array_views(u64 first, u64 end) {
    constexpr usize kGroup = DescriptorSlotGroup::kSlots;
    end = std::min<u64>(end, records.size());
    bool again = false;
    for (u64 at = first; at < end;) {
        const usize run = static_cast<usize>(std::min<u64>(end - at, kGroup - at % kGroup));
        DescriptorSlotGroup& group = slot_group(static_cast<usize>(at));
        const u64 fresh = DescriptorSlotGroup::mask(static_cast<usize>(at), run) &
                          ~group.array_read.load(std::memory_order_relaxed);
        if (fresh != 0) {
            u64 reshaped = 0;
            group.hold(fresh);
            group.array_read.fetch_or(fresh, std::memory_order_relaxed);
            // Reading records that were never written would give them memory.
            if (group.writes.load(std::memory_order_relaxed) != 0u) {
                const usize base = static_cast<usize>(at - at % kGroup);
                for (u64 left = fresh; left != 0; left &= left - 1u) {
                    const u32 bit = static_cast<u32>(std::countr_zero(left));
                    if (records[base + bit].has_flat_texture_view()) reshaped |= u64{1} << bit;
                }
            }
            group.release(fresh);
            if (reshaped != 0) {
                group.changed.fetch_or(reshaped, std::memory_order_release);
                note_written(static_cast<usize>(at / kGroup), reshaped);
                again = true;
            }
        }
        at += run;
    }
    if (again) end_watches();
}

void DescriptorHeap::take_writes(HeapWindowMirror& mirror) {
    for (usize word = 0; word < written_groups.size(); ++word) {
        if (written_groups[word].load(std::memory_order_seq_cst) == 0) continue;
        u64 groups = written_groups[word].exchange(0, std::memory_order_seq_cst);
        for (; groups != 0; groups &= groups - 1u) {
            const usize index = word * 64u + static_cast<usize>(std::countr_zero(groups));
            DescriptorSlotGroup& group = slot_groups[index];
            // A write that comes after this load sets the group's bit again.
            u64 written = group.written.load(std::memory_order_seq_cst);
            group.taken.fetch_or(written, std::memory_order_seq_cst);
            group.written.fetch_and(~written, std::memory_order_seq_cst);
            const u64 changed =
                group.changed.fetch_and(~written, std::memory_order_acq_rel) & written;
            const u64 repeated = written & ~changed;
            // One span for each run of written slots.
            while (written != 0) {
                const u32 low = static_cast<u32>(std::countr_zero(written));
                const u32 run = static_cast<u32>(std::countr_one(written >> low));
                const u64 slots = DescriptorSlotGroup::mask(low, run);
                mirror.mark_dirty_span(static_cast<u32>(index * DescriptorSlotGroup::kSlots) + low,
                                       run, (repeated & slots) >> low);
                written &= ~slots;
            }
        }
    }
}

bool DescriptorHeap::settled(std::span<const HeapWindowRange> ranges) const {
    constexpr usize kGroup = DescriptorSlotGroup::kSlots;
    usize budget = 1024;
    for (const HeapWindowRange& range : ranges) {
        const usize end = std::min<usize>(range.end, records.size());
        for (usize at = range.begin; at < end;) {
            if (budget-- == 0) return false;
            const usize run = std::min(end - at, kGroup - at % kGroup);
            const u64 slots = DescriptorSlotGroup::mask(at, run);
            const DescriptorSlotGroup& group = slot_groups[at / kGroup];
            // In this order: a slot leaves `written` after it is in `taken`.
            if ((group.written.load(std::memory_order_seq_cst) & slots) != 0 ||
                (group.taken.load(std::memory_order_seq_cst) & slots) != 0) {
                return false;
            }
            at += run;
        }
    }
    return true;
}

void HeapWindowMirror::mark_dirty_span(u32 begin, u32 count, u64 repeated) {
    if (count == 1) {
        mark_dirty(begin, repeated != 0);
        return;
    }
    const u32 end = begin + count;
    const usize slots = dirty_position.size();
    const usize required = std::min(slots, dirty_list.size() + count);
    if (required > dirty_list.capacity()) {
        dirty_list.reserve(std::min(slots, std::max(required, dirty_list.capacity() * 2u)));
    }
    for (u32 slot = begin; slot < end; ++slot) {
        mark_dirty_slot(slot, ((repeated >> (slot - begin)) & 1u) != 0);
    }
    dirty_end = std::max(dirty_end, end);
    if (dirty_begin) *dirty_begin = std::min(*dirty_begin, begin);
    if (dirty_residue_ends) {
        // Each residue appears once in the final four slots. A smaller
        // span only extends the residues it touches.
        for (u32 distance = 0; distance < std::min<u32>(count, 4u); ++distance) {
            const u32 slot = end - 1u - distance;
            u32& bound = (*dirty_residue_ends)[slot & 3u];
            bound = std::max(bound, slot + 1u);
        }
    }
}

void Frontend::create_descriptor_heap(Marshaler& m, Device& device) {
    // CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **)
    const GuestAddr desc = m.arg_ptr(1);
    const GuestAddr out = m.arg_ptr(3);
    if (out != 0) (void)write_pointer(out, 0);
    if (desc == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const auto& l = layout::D3D12_DESCRIPTOR_HEAP_DESC[m_is_64bit];
    auto heap = std::make_unique<DescriptorHeap>();
    heap->device = device.address;
    heap->type = read_u32(desc + l.Type);
    const u32 count = read_u32(desc + l.NumDescriptors);
    heap->flags = read_u32(desc + l.Flags);
    heap->node_mask = read_u32(desc + l.NodeMask);
    const bool visible =
        (heap->flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
    // Learn (D3D12_DESCRIPTOR_HEAP_DESC): only CBV/SRV/UAV and sampler heaps
    // may be shader visible (measured: an RTV one is E_INVALIDARG,
    // d12core_facts_probe rtv_heap_shader_visible), within the sizes Learn
    // gives for shader-visible heaps (resource binding tier 1/2).
    // Measured (a03 heaps): an empty heap is fine, and GetDesc reports a
    // NodeMask of 0 as 1. Measured (a03 heaps "type4", and types 5, 6,
    // 0x7fffffff, 0xffffffff; WARP and NVIDIA x64): the runtime takes any
    // Type past the defined ones for a heap that is not shader visible --
    // its descriptors have increment 0 -- and refuses it shader visible.
    if (heap->node_mask > 1 ||
        (heap->flags & ~D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0 ||
        (visible && heap->type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
         heap->type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) ||
        (visible && heap->type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
         count > D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1) ||
        (visible && heap->type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER &&
         count > D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE)) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (heap->node_mask == 0) heap->node_mask = 1;
    if (out == 0) {
        // Measured (a03 heaps "ppvHeap=NULL"): a validation-only call.
        m.set_return(S_FALSE);
        return;
    }
    const usize bytes =
        (std::max<usize>(1, static_cast<usize>(count) * descriptor_increment()) +
         0xFFFFu) &
        ~usize{0xFFFFu};
    // Reserved, never committed and never accessible: CPU handles are names.
    heap->cpu_base = m_memory.map_first_fit(DESCRIPTOR_RANGE_HINT, bytes,
                                            MemoryProtection::None,
                                            /*committed=*/false, 0x10000u);
    if (heap->cpu_base == 0) {
        m.set_return(E_OUTOFMEMORY);
        return;
    }
    heap->cpu_reserved = bytes;
    heap->gpu_base = m_next_gpu_handle;
    m_next_gpu_handle += bytes + 0x10000u;
    heap->set_slot_count(count);
    DescriptorHeap* raw = heap.get();
    const u32 result = return_new_object(std::move(heap), m.arg_ptr(2), out);
    if (result == S_OK) {
        m_cpu_heaps.emplace(raw->cpu_base, raw);
        index_cpu_heap(*raw, true);
        m_gpu_heaps.emplace(raw->gpu_base, raw);
    }
    m.set_return(result);
}

void Frontend::descriptor_heap_method(Marshaler& m, DescriptorHeap& heap,
                                      usize slot) {
    switch (slot) {
    case DescriptorHeapSlot::GetDesc: {
        // Hidden return pointer (_WIN32 C interface): This, RetVal.
        const GuestAddr out = m.arg_ptr(1);
        if (out != 0) {
            const auto& l = layout::D3D12_DESCRIPTOR_HEAP_DESC[m_is_64bit];
            (void)m_memory.write_u32(out + l.Type, heap.type);
            (void)m_memory.write_u32(out + l.NumDescriptors,
                                     static_cast<u32>(heap.records.size()));
            (void)m_memory.write_u32(out + l.Flags, heap.flags);
            (void)m_memory.write_u32(out + l.NodeMask, heap.node_mask);
        }
        m.set_return(out);
        return;
    }
    case DescriptorHeapSlot::GetCPUDescriptorHandleForHeapStart: {
        // D3D12_CPU_DESCRIPTOR_HANDLE { SIZE_T ptr }, through the hidden
        // return pointer on both bitnesses (SDK C interface, _WIN32 branch).
        const GuestAddr out = m.arg_ptr(1);
        if (out != 0) (void)write_pointer(out, heap.cpu_base);
        m.set_return(out);
        return;
    }
    case DescriptorHeapSlot::GetGPUDescriptorHandleForHeapStart: {
        // D3D12_GPU_DESCRIPTOR_HANDLE { UINT64 ptr }.
        const GuestAddr out = m.arg_ptr(1);
        if (out != 0) (void)m_memory.write_u64(out, heap.gpu_base);
        m.set_return(out);
        return;
    }
    default:
        unimplemented("ID3D12DescriptorHeap", "slot");
        m.set_return(E_NOTIMPL);
        return;
    }
}

void Frontend::index_cpu_heap(DescriptorHeap& heap, bool live) {
    if (heap.cpu_base < DESCRIPTOR_RANGE_HINT) return;
    const u64 first = (heap.cpu_base - DESCRIPTOR_RANGE_HINT) >> DESCRIPTOR_PART_SHIFT;
    const u64 count = heap.cpu_reserved >> DESCRIPTOR_PART_SHIFT;
    if (first >= kIndexedHandleParts || count > kIndexedHandleParts - first) return;
    if (live && m_cpu_heap_parts.size() < first + count) {
        m_cpu_heap_parts.resize(static_cast<usize>(first + count));
    }
    std::fill_n(m_cpu_heap_parts.begin() + static_cast<std::ptrdiff_t>(first), count,
                live ? &heap : nullptr);
}

Descriptor* Frontend::cpu_descriptor(GuestAddr handle, DescriptorHeap** out) {
    const u64 part = (handle - DESCRIPTOR_RANGE_HINT) >> DESCRIPTOR_PART_SHIFT;
    DescriptorHeap* heap =
        part < m_cpu_heap_parts.size() ? m_cpu_heap_parts[static_cast<usize>(part)] : nullptr;
    if (heap == nullptr) [[unlikely]] {
        auto entry = m_cpu_heaps.upper_bound(handle);
        if (entry == m_cpu_heaps.begin()) return nullptr;
        heap = std::prev(entry)->second;
    }
    const u64 delta = handle - heap->cpu_base;
    if (handle < heap->cpu_base || delta % descriptor_increment() != 0) {
        return nullptr;
    }
    const u64 index = delta / descriptor_increment();
    if (index >= heap->records.size()) return nullptr;
    if (out != nullptr) *out = heap;
    return &heap->records[static_cast<usize>(index)];
}

DescriptorHeap* Frontend::gpu_descriptor(u64 handle, u32& index) {
    auto entry = m_gpu_heaps.upper_bound(handle);
    if (entry == m_gpu_heaps.begin()) return nullptr;
    --entry;
    DescriptorHeap* heap = entry->second;
    const u64 delta = handle - heap->gpu_base;
    if (handle < heap->gpu_base || delta % descriptor_increment() != 0) {
        return nullptr;
    }
    const u64 slot = delta / descriptor_increment();
    if (slot >= heap->records.size()) return nullptr;
    index = static_cast<u32>(slot);
    return heap;
}

// =============================================================================
// Views
// =============================================================================

namespace {

/// Room for any D3D12_*_VIEW_DESC.
constexpr usize kViewDescBytes = 64;

/// create_view's constant-buffer view: the description's location and size,
/// written when both are 256-aligned.
[[gnu::always_inline]] inline void write_cbv_view(Frontend& f, GuestAddr desc,
                                                  DescriptorHeap* heap,
                                                  Descriptor* record,
                                                  Descriptor& view,
                                                  const char* api) {
    if (desc == 0) return;
    const auto& l = layout::D3D12_CONSTANT_BUFFER_VIEW_DESC[f.m_is_64bit];
    const GuestFields<kViewDescBytes> in(f, desc, l.size);
    view.first_element = in.read_u64(desc + l.BufferLocation);
    view.num_elements = in.read_u32(desc + l.SizeInBytes);
    // Learn (D3D12_CONSTANT_BUFFER_VIEW_DESC): SizeInBytes is a multiple
    // of 256; BufferLocation 256-aligned (0 = a null view).
    if (view.num_elements % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT !=
            0 ||
        view.first_element %
                D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT != 0) {
        d3d12_diag("%s: unaligned CBV", api);
        return;
    }
    heap->write(record, view);
    return;
}

/// create_view's view with a null description: the whole resource as it
/// was created.
[[gnu::always_inline]] inline void write_default_view(DescriptorHeap* heap,
                                                      Descriptor* record,
                                                      Descriptor& view,
                                                      Resource* resource,
                                                      DescriptorType type,
                                                      const char* api) {
    // A null description views the whole resource as it was created;
    // with no resource either there is nothing to describe.
    if (resource == nullptr) return;
    view.default_view = true;
    view.format = resource->desc.format;
    view.mip_levels = resource->desc.mip_levels;
    view.array_size = resource->array_size();
    view.component_mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    switch (resource->desc.dimension) {
    case D3D12_RESOURCE_DIMENSION_BUFFER:
        // Learn: a buffer needs a description for every view type.
        d3d12_diag("%s: buffer view without a description", api);
        return;
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        view.dimension = view.array_size > 1
                             ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY
                             : D3D12_SRV_DIMENSION_TEXTURE1D;
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (resource->desc.sample_count > 1) {
            view.dimension =
                type == DescriptorType::Dsv
                    ? (view.array_size > 1
                           ? D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY
                           : D3D12_DSV_DIMENSION_TEXTURE2DMS)
                    : (view.array_size > 1
                           ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY
                           : D3D12_SRV_DIMENSION_TEXTURE2DMS);
        } else if (type == DescriptorType::Dsv) {
            view.dimension = view.array_size > 1
                                 ? D3D12_DSV_DIMENSION_TEXTURE2DARRAY
                                 : D3D12_DSV_DIMENSION_TEXTURE2D;
        } else {
            view.dimension = view.array_size > 1
                                 ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY
                                 : D3D12_SRV_DIMENSION_TEXTURE2D;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        view.dimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        // An RTV/UAV of a volume covers every W slice of mip 0.
        view.array_size = resource->desc.depth_or_array_size;
        break;
    default:
        return;
    }
    if (type == DescriptorType::Dsv &&
        resource->desc.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        view.dimension = view.array_size > 1
                             ? D3D12_DSV_DIMENSION_TEXTURE1DARRAY
                             : D3D12_DSV_DIMENSION_TEXTURE1D;
    }
    if (type != DescriptorType::Srv) view.mip_levels = 1;
    if (type == DescriptorType::Srv) prepare_texture_srv(view, *resource);
    heap->write(record, view);
}

/// create_view's D3D12_SHADER_RESOURCE_VIEW_DESC; false when create_view
/// returns here (an acceleration-structure view is then already written).
[[gnu::always_inline]] inline bool read_srv_view(Frontend& f, GuestAddr desc,
                                                 Descriptor& view,
                                                 Resource* resource,
                                                 DescriptorHeap* heap,
                                                 Descriptor* record,
                                                 const char* api) {
    const auto& l = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[f.m_is_64bit];
    const GuestFields<kViewDescBytes> in(f, desc, l.size);
    view.format = in.read_u32(desc + l.Format);
    view.dimension = in.read_u32(desc + l.ViewDimension);
    view.component_mapping = in.read_u32(desc + l.Shader4ComponentMapping);
    switch (view.dimension) {
    case D3D12_SRV_DIMENSION_BUFFER:
        view.first_element = in.read_u64(desc + l.Buffer_FirstElement);
        view.num_elements = in.read_u32(desc + l.Buffer_NumElements);
        view.structure_stride = in.read_u32(desc + l.Buffer_StructureByteStride);
        view.flags = in.read_u32(desc + l.Buffer_Flags);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        view.most_detailed_mip = in.read_u32(desc + l.Texture1D_MostDetailedMip);
        view.mip_levels = in.read_u32(desc + l.Texture1D_MipLevels);
        view.min_lod = in.read_f32(desc + l.Texture1D_ResourceMinLODClamp);
        view.array_size = 1;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        view.most_detailed_mip =
            in.read_u32(desc + l.Texture1DArray_MostDetailedMip);
        view.mip_levels = in.read_u32(desc + l.Texture1DArray_MipLevels);
        view.first_slice = in.read_u32(desc + l.Texture1DArray_FirstArraySlice);
        view.array_size = in.read_u32(desc + l.Texture1DArray_ArraySize);
        view.min_lod = in.read_f32(desc + l.Texture1DArray_ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        view.most_detailed_mip = in.read_u32(desc + l.Texture2D_MostDetailedMip);
        view.mip_levels = in.read_u32(desc + l.Texture2D_MipLevels);
        view.plane_slice = in.read_u32(desc + l.Texture2D_PlaneSlice);
        view.min_lod = in.read_f32(desc + l.Texture2D_ResourceMinLODClamp);
        view.array_size = 1;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        view.most_detailed_mip =
            in.read_u32(desc + l.Texture2DArray_MostDetailedMip);
        view.mip_levels = in.read_u32(desc + l.Texture2DArray_MipLevels);
        view.first_slice = in.read_u32(desc + l.Texture2DArray_FirstArraySlice);
        view.array_size = in.read_u32(desc + l.Texture2DArray_ArraySize);
        view.plane_slice = in.read_u32(desc + l.Texture2DArray_PlaneSlice);
        view.min_lod = in.read_f32(desc + l.Texture2DArray_ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMS:
        view.mip_levels = 1;
        view.array_size = 1;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
        view.mip_levels = 1;
        view.first_slice = in.read_u32(desc + l.Texture2DMSArray_FirstArraySlice);
        view.array_size = in.read_u32(desc + l.Texture2DMSArray_ArraySize);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        view.most_detailed_mip = in.read_u32(desc + l.Texture3D_MostDetailedMip);
        view.mip_levels = in.read_u32(desc + l.Texture3D_MipLevels);
        view.min_lod = in.read_f32(desc + l.Texture3D_ResourceMinLODClamp);
        view.array_size = 1;
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        view.most_detailed_mip =
            in.read_u32(desc + l.TextureCube_MostDetailedMip);
        view.mip_levels = in.read_u32(desc + l.TextureCube_MipLevels);
        view.min_lod = in.read_f32(desc + l.TextureCube_ResourceMinLODClamp);
        view.array_size = 6;
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
        view.most_detailed_mip =
            in.read_u32(desc + l.TextureCubeArray_MostDetailedMip);
        view.mip_levels = in.read_u32(desc + l.TextureCubeArray_MipLevels);
        view.first_slice =
            in.read_u32(desc + l.TextureCubeArray_First2DArrayFace);
        view.array_size =
            in.read_u32(desc + l.TextureCubeArray_NumCubes) * 6u;
        view.min_lod =
            in.read_f32(desc + l.TextureCubeArray_ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE:
        // D3D12_RAYTRACING_ACCELERATION_STRUCTURE_SRV: the view is the
        // structure's GPU VA (Location); pResource must be NULL.
        if (resource != nullptr) {
            d3d12_diag("%s: an acceleration-structure view names a resource", api);
            return false;
        }
        view.first_element =
            in.read_u64(desc + l.RaytracingAccelerationStructure_Location);
        heap->write(record, view);
        return false;
    default:
        return false;
    }
    // MipLevels -1 means "every mip from MostDetailedMip down".
    if (resource != nullptr && view.mip_levels == 0xFFFFFFFFu) {
        view.mip_levels =
            resource->desc.mip_levels > view.most_detailed_mip
                ? resource->desc.mip_levels - view.most_detailed_mip
                : 0u;
    }
    return true;
}

/// create_view's D3D12_UNORDERED_ACCESS_VIEW_DESC and counter resource;
/// false when create_view returns here.
[[gnu::always_inline]] inline bool read_uav_view(Frontend& f, GuestAddr desc,
                                                 GuestAddr counter_address,
                                                 Descriptor& view) {
    const auto& l = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[f.m_is_64bit];
    const GuestFields<kViewDescBytes> in(f, desc, l.size);
    view.format = in.read_u32(desc + l.Format);
    view.dimension = in.read_u32(desc + l.ViewDimension);
    view.mip_levels = 1;
    switch (view.dimension) {
    case D3D12_UAV_DIMENSION_BUFFER:
        view.first_element = in.read_u64(desc + l.Buffer_FirstElement);
        view.num_elements = in.read_u32(desc + l.Buffer_NumElements);
        view.structure_stride = in.read_u32(desc + l.Buffer_StructureByteStride);
        view.counter_offset = in.read_u64(desc + l.Buffer_CounterOffsetInBytes);
        view.flags = in.read_u32(desc + l.Buffer_Flags);
        break;
    case D3D12_UAV_DIMENSION_TEXTURE1D:
        view.most_detailed_mip = in.read_u32(desc + l.Texture1D_MipSlice);
        view.array_size = 1;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
        view.most_detailed_mip = in.read_u32(desc + l.Texture1DArray_MipSlice);
        view.first_slice = in.read_u32(desc + l.Texture1DArray_FirstArraySlice);
        view.array_size = in.read_u32(desc + l.Texture1DArray_ArraySize);
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2D:
        view.most_detailed_mip = in.read_u32(desc + l.Texture2D_MipSlice);
        view.plane_slice = in.read_u32(desc + l.Texture2D_PlaneSlice);
        view.array_size = 1;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
        view.most_detailed_mip = in.read_u32(desc + l.Texture2DArray_MipSlice);
        view.first_slice = in.read_u32(desc + l.Texture2DArray_FirstArraySlice);
        view.array_size = in.read_u32(desc + l.Texture2DArray_ArraySize);
        view.plane_slice = in.read_u32(desc + l.Texture2DArray_PlaneSlice);
        break;
    case D3D12_UAV_DIMENSION_TEXTURE3D:
        view.most_detailed_mip = in.read_u32(desc + l.Texture3D_MipSlice);
        view.first_slice = in.read_u32(desc + l.Texture3D_FirstWSlice);
        view.array_size = in.read_u32(desc + l.Texture3D_WSize);
        break;
    default:
        // TEXTURE2DMS / TEXTURE2DMSARRAY UAVs (SDK 26100, 6 and 7) need
        // multisample UAV support, which the caps pass reports absent.
        unimplemented("ID3D12Device::CreateUnorderedAccessView",
                      "multisample UAV dimensions");
        return false;
    }
    if (counter_address != 0) {
        Resource* counter = f.find<Resource>(counter_address, Kind::Resource);
        if (counter == nullptr || !counter->is_buffer()) return false;
        view.counter = counter->address;
        view.counter_serial = counter->serial;
    }
    return true;
}

/// create_view's D3D12_RENDER_TARGET_VIEW_DESC; false when create_view
/// returns here.
[[gnu::always_inline]] inline bool read_rtv_view(Frontend& f, GuestAddr desc,
                                                 Descriptor& view) {
    const auto& l = layout::D3D12_RENDER_TARGET_VIEW_DESC[f.m_is_64bit];
    const GuestFields<kViewDescBytes> in(f, desc, l.size);
    view.format = in.read_u32(desc + l.Format);
    view.dimension = in.read_u32(desc + l.ViewDimension);
    view.mip_levels = 1;
    switch (view.dimension) {
    case D3D12_RTV_DIMENSION_BUFFER:
        view.first_element = in.read_u64(desc + l.Buffer_FirstElement);
        view.num_elements = in.read_u32(desc + l.Buffer_NumElements);
        break;
    case D3D12_RTV_DIMENSION_TEXTURE1D:
        view.most_detailed_mip = in.read_u32(desc + l.Texture1D_MipSlice);
        view.array_size = 1;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE1DARRAY:
        view.most_detailed_mip = in.read_u32(desc + l.Texture1DArray_MipSlice);
        view.first_slice = in.read_u32(desc + l.Texture1DArray_FirstArraySlice);
        view.array_size = in.read_u32(desc + l.Texture1DArray_ArraySize);
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2D:
        view.most_detailed_mip = in.read_u32(desc + l.Texture2D_MipSlice);
        view.plane_slice = in.read_u32(desc + l.Texture2D_PlaneSlice);
        view.array_size = 1;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
        view.most_detailed_mip = in.read_u32(desc + l.Texture2DArray_MipSlice);
        view.first_slice = in.read_u32(desc + l.Texture2DArray_FirstArraySlice);
        view.array_size = in.read_u32(desc + l.Texture2DArray_ArraySize);
        view.plane_slice = in.read_u32(desc + l.Texture2DArray_PlaneSlice);
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2DMS:
        view.array_size = 1;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:
        view.first_slice = in.read_u32(desc + l.Texture2DMSArray_FirstArraySlice);
        view.array_size = in.read_u32(desc + l.Texture2DMSArray_ArraySize);
        break;
    case D3D12_RTV_DIMENSION_TEXTURE3D:
        view.most_detailed_mip = in.read_u32(desc + l.Texture3D_MipSlice);
        view.first_slice = in.read_u32(desc + l.Texture3D_FirstWSlice);
        view.array_size = in.read_u32(desc + l.Texture3D_WSize);
        break;
    default:
        return false;
    }
    return true;
}

/// create_view's D3D12_DEPTH_STENCIL_VIEW_DESC; false when create_view
/// returns here.
[[gnu::always_inline]] inline bool read_dsv_view(Frontend& f, GuestAddr desc,
                                                 Descriptor& view) {
    const auto& l = layout::D3D12_DEPTH_STENCIL_VIEW_DESC[f.m_is_64bit];
    const GuestFields<kViewDescBytes> in(f, desc, l.size);
    view.format = in.read_u32(desc + l.Format);
    view.dimension = in.read_u32(desc + l.ViewDimension);
    view.flags = in.read_u32(desc + l.Flags);
    view.mip_levels = 1;
    switch (view.dimension) {
    case D3D12_DSV_DIMENSION_TEXTURE1D:
        view.most_detailed_mip = in.read_u32(desc + l.Texture1D_MipSlice);
        view.array_size = 1;
        break;
    case D3D12_DSV_DIMENSION_TEXTURE1DARRAY:
        view.most_detailed_mip = in.read_u32(desc + l.Texture1DArray_MipSlice);
        view.first_slice = in.read_u32(desc + l.Texture1DArray_FirstArraySlice);
        view.array_size = in.read_u32(desc + l.Texture1DArray_ArraySize);
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2D:
        view.most_detailed_mip = in.read_u32(desc + l.Texture2D_MipSlice);
        view.array_size = 1;
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
        view.most_detailed_mip = in.read_u32(desc + l.Texture2DArray_MipSlice);
        view.first_slice = in.read_u32(desc + l.Texture2DArray_FirstArraySlice);
        view.array_size = in.read_u32(desc + l.Texture2DArray_ArraySize);
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2DMS:
        view.array_size = 1;
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY:
        view.first_slice = in.read_u32(desc + l.Texture2DMSArray_FirstArraySlice);
        view.array_size = in.read_u32(desc + l.Texture2DMSArray_ArraySize);
        break;
    default:
        return false;
    }
    return true;
}

}  // namespace

void Frontend::create_view(Marshaler& m, DescriptorType type) {
    // CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC *, dest)
    // CreateShaderResourceView(ID3D12Resource *, const ..._DESC *, dest)
    // CreateUnorderedAccessView(ID3D12Resource *, ID3D12Resource *counter,
    //                           const ..._DESC *, dest)
    // CreateRenderTargetView / CreateDepthStencilView(resource, desc, dest)
    // Every one returns void; an invalid call leaves the destination as it
    // was (the runtime drops it; the debug layer is where it would be
    // reported).
    GuestAddr resource_address = 0;
    GuestAddr counter_address = 0;
    GuestAddr desc = 0;
    GuestAddr dest = 0;
    switch (type) {
    case DescriptorType::Cbv:
        desc = m.arg_ptr(1);
        dest = m.arg_ptr(2);
        break;
    case DescriptorType::Uav:
        resource_address = m.arg_ptr(1);
        counter_address = m.arg_ptr(2);
        desc = m.arg_ptr(3);
        dest = m.arg_ptr(4);
        break;
    default:
        resource_address = m.arg_ptr(1);
        desc = m.arg_ptr(2);
        dest = m.arg_ptr(3);
        break;
    }
    m.set_return(0);
    const char* api = type == DescriptorType::Cbv   ? "CreateConstantBufferView"
                      : type == DescriptorType::Srv ? "CreateShaderResourceView"
                      : type == DescriptorType::Uav ? "CreateUnorderedAccessView"
                      : type == DescriptorType::Rtv ? "CreateRenderTargetView"
                                                    : "CreateDepthStencilView";
    DescriptorHeap* heap = nullptr;
    Descriptor* record = cpu_descriptor(dest, &heap);
    if (record == nullptr || heap->type != heap_type_for(type)) {
        d3d12_diag("%s: 0x%llx is not a descriptor of a matching heap", api,
                   static_cast<unsigned long long>(dest));
        return;
    }
    Descriptor view{};
    view.type = type;
    Resource* resource = nullptr;
    if (resource_address != 0) {
        resource = find<Resource>(resource_address, Kind::Resource);
        if (resource == nullptr) {
            d3d12_diag("%s: pResource 0x%llx is not a resource", api,
                       static_cast<unsigned long long>(resource_address));
            return;
        }
        view.resource = resource->address;
        view.resource_serial = resource->serial;
        view.gpu_unwritten = resource->gpu_unwritten();
        // Learn, ALLOW_SIMULTANEOUS_ACCESS: such a render target decays at
        // the end of a submission, so the next one may read it unbarriered.
        if (type == DescriptorType::Rtv &&
            (resource->desc.flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0) {
            m_submissions_order_all.store(true, std::memory_order_relaxed);
        }
    }
    if (resource != nullptr && resource->feedback_map) {
        // Learn (CreateSamplerFeedbackUnorderedAccessView): a feedback map
        // is viewed only through that call.
        d3d12_diag("%s: a sampler feedback map takes only "
                   "CreateSamplerFeedbackUnorderedAccessView", api);
        return;
    }
    if (type == DescriptorType::Cbv) {
        write_cbv_view(*this, desc, heap, record, view, api);
        return;
    }
    if (desc == 0) {
        write_default_view(heap, record, view, resource, type, api);
        return;
    }
    // A described view (the resource may be null: a null descriptor of that
    // dimension, which reads 0 and drops writes).
    switch (type) {
    case DescriptorType::Srv:
        if (!read_srv_view(*this, desc, view, resource, heap, record, api)) {
            return;
        }
        break;
    case DescriptorType::Uav:
        if (!read_uav_view(*this, desc, counter_address, view)) return;
        break;
    case DescriptorType::Rtv:
        if (!read_rtv_view(*this, desc, view)) return;
        break;
    case DescriptorType::Dsv:
        if (!read_dsv_view(*this, desc, view)) return;
        break;
    default:
        return;
    }
    // (An acceleration structure's view, which names no resource either, is
    // written above.)
    if (resource == nullptr) view.gpu_unwritten = true;
    // UINT_MAX array / mip counts: every slice or mip from the first on
    // (Learn, D3D12_TEX2D_ARRAY_RTV ArraySize, D3D12_TEX2D_SRV MipLevels).
    if (resource != nullptr && !resource->is_buffer()) {
        const u32 slices =
            resource->desc.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                ? std::max(1u, resource->desc.depth_or_array_size >>
                                   std::min(view.most_detailed_mip, 31u))
                : resource->array_size();
        if (view.array_size == 0xFFFFFFFFu) {
            view.array_size = slices > view.first_slice ? slices - view.first_slice : 0u;
        }
        const u32 mips = std::max(1u, resource->desc.mip_levels);
        if (view.mip_levels == 0xFFFFFFFFu) {
            view.mip_levels =
                mips > view.most_detailed_mip ? mips - view.most_detailed_mip : 0u;
        }
    }
    // A view format of UNKNOWN takes the resource's (Learn, the *_VIEW_DESC
    // Format members).
    if (resource != nullptr && view.format == DXGI_FORMAT_UNKNOWN &&
        !(type == DescriptorType::Srv &&
          view.dimension == D3D12_SRV_DIMENSION_BUFFER) &&
        !(type == DescriptorType::Uav &&
          view.dimension == D3D12_UAV_DIMENSION_BUFFER)) {
        view.format = resource->desc.format;
    }
    // Measured (a03 invalid_view "SRV RGBA8 texture as BGRA8"): a texture
    // view in a format outside the resource's cast family is an invalid
    // call that removes the device.
    if (type == DescriptorType::Srv && resource != nullptr &&
        !resource->is_buffer() && view.format != resource->desc.format &&
        !same_cast_family(view.format, resource->desc.format)) {
        remove_device(DXGI_ERROR_INVALID_CALL,
                      "a shader resource view format outside the resource's "
                      "cast family");
        return;
    }
    if (type == DescriptorType::Srv && resource != nullptr) {
        prepare_texture_srv(view, *resource);
        view.untextured = untextured_classes(view, resource);
    }
    heap->write(record, view);
}

void Frontend::create_feedback_view(Marshaler& m) {
    // void CreateSamplerFeedbackUnorderedAccessView(
    //     ID3D12Resource *pTargetedResource, ID3D12Resource *pFeedbackResource,
    //     D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor).
    // DirectX-Specs "Sampler Feedback": the view pairs the feedback map with
    // the texture whose sampling it records; a null feedback resource is a
    // null descriptor. The map has the paired texture's width, height, mip
    // count and array size. An invalid call leaves the destination as it
    // was, as the other Create*View calls do.
    m.set_return(0);
    const char* api = "ID3D12Device8::CreateSamplerFeedbackUnorderedAccessView";
    const GuestAddr paired_address = m.arg_ptr(1);
    const GuestAddr feedback_address = m.arg_ptr(2);
    DescriptorHeap* heap = nullptr;
    Descriptor* record = cpu_descriptor(m.arg_ptr(3), &heap);
    if (record == nullptr || heap->type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        d3d12_diag("%s: not a CBV_SRV_UAV descriptor", api);
        return;
    }
    Descriptor view{};
    view.type = DescriptorType::Uav;
    if (feedback_address == 0) {
        view.gpu_unwritten = true;
        heap->write(record, view);
        return;
    }
    Resource* feedback = find<Resource>(feedback_address, Kind::Resource);
    Resource* paired = paired_address != 0 ? find<Resource>(paired_address, Kind::Resource) : nullptr;
    if (feedback == nullptr || !feedback->feedback_map || paired == nullptr ||
        paired->desc.dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || paired->feedback_map ||
        paired->desc.width != feedback->desc.width || paired->desc.height != feedback->desc.height ||
        paired->desc.mip_levels != feedback->desc.mip_levels ||
        paired->desc.depth_or_array_size != feedback->desc.depth_or_array_size) {
        d3d12_diag("%s: not a feedback map and its paired texture", api);
        return;
    }
    view.resource = feedback->address;
    view.resource_serial = feedback->serial;
    view.dimension = D3D12_UAV_DIMENSION_BUFFER;
    view.format = DXGI_FORMAT_R32_TYPELESS;
    view.flags = D3D12_BUFFER_UAV_FLAG_RAW;
    view.first_element = 0;
    view.num_elements = static_cast<u32>(feedback->feedback.total_words());
    view.mip_levels = feedback->desc.mip_levels;
    view.array_size = feedback->array_size();
    heap->write(record, view);
}

bool Frontend::read_sampler(GuestAddr address, bool desc2,
                            SamplerState& out) const {
    if (address == 0) return false;
    // D3D12_SAMPLER_DESC2 is D3D12_SAMPLER_DESC plus Flags, at identical
    // offsets (its border colour is a union of float and uint arrays).
    const auto& l = layout::D3D12_SAMPLER_DESC2[m_is_64bit];
    static_assert(layout::D3D12_SAMPLER_DESC[1].MaxLOD ==
                  layout::D3D12_SAMPLER_DESC2[1].MaxLOD);
    out.filter = read_u32(address + l.Filter);
    out.address_u = read_u32(address + l.AddressU);
    out.address_v = read_u32(address + l.AddressV);
    out.address_w = read_u32(address + l.AddressW);
    out.mip_lod_bias = read_f32(address + l.MipLODBias);
    out.max_anisotropy = read_u32(address + l.MaxAnisotropy);
    out.comparison_func = read_u32(address + l.ComparisonFunc);
    for (u32 c = 0; c < 4; ++c) {
        out.border[c] = read_u32(address + l.FloatBorderColor + c * 4);
    }
    out.min_lod = read_f32(address + l.MinLOD);
    out.max_lod = read_f32(address + l.MaxLOD);
    out.flags = desc2 ? read_u32(address + l.Flags) : 0u;
    return true;
}

void Frontend::create_sampler(Marshaler& m, bool desc2) {
    // CreateSampler(const D3D12_SAMPLER_DESC *, dest) / CreateSampler2.
    const GuestAddr desc = m.arg_ptr(1);
    const GuestAddr dest = m.arg_ptr(2);
    m.set_return(0);
    DescriptorHeap* heap = nullptr;
    Descriptor* record = cpu_descriptor(dest, &heap);
    if (record == nullptr || heap->type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        return;
    }
    Descriptor view{};
    view.type = DescriptorType::Sampler;
    view.sampler = SamplerState{};
    if (!read_sampler(desc, desc2, view.sampler)) return;
    // The descriptor is stored whole. Replay writes the sampler-state record
    // the shader branches on (border twin, MINIMUM/MAXIMUM, non-normalized
    // coordinates). A flag or border that cannot be applied is not stored:
    // binding the nearest Metal sampler would sample the wrong colour.
    const SamplerState& state = view.sampler;
    D3DSamplerFields fields{};
    fields.filter = state.filter;
    fields.address_u = state.address_u;
    fields.address_v = state.address_v;
    fields.address_w = state.address_w;
    fields.mip_lod_bias = state.mip_lod_bias;
    fields.max_anisotropy = state.max_anisotropy;
    fields.comparison_func = state.comparison_func;
    for (u32 c = 0; c < 4; ++c) {
        std::memcpy(&fields.border[c], &state.border[c], 4);
    }
    fields.min_lod = state.min_lod;
    fields.max_lod = state.max_lod;
    fields.flags = state.flags;
    if ((state.flags & kD3DSamplerFlagNonNormalized) != 0u &&
        !d3d_sampler_non_normalized_legal(fields)) {
        // The same restrictions a 1.2 static sampler is rejected for.
        // CreateSampler is void; an illegal descriptor removes the device.
        remove_device(DXGI_ERROR_INVALID_CALL,
                      "non-normalized sampler constraints");
        return;
    }
    if (!d3d_sampler_honoured(fields)) {
        unimplemented("ID3D12Device::CreateSampler",
                      "a UINT border colour other than (0,0,0,0), (0,0,0,1) "
                      "or (1,1,1,1), or a sampler flag other than "
                      "UINT_BORDER_COLOR or NON_NORMALIZED_COORDINATES");
        return;
    }
    ::vitreo::graphics::compile_profile::note(::vitreo::graphics::compile_profile::SamplerCreated);
    if (d3d_minmax_reduction_filter(state.filter)) {
        // How often apps use one (the sample instructions' reduction helper
        // runs only for these): counted, and named once.
        ::vitreo::graphics::compile_profile::note(::vitreo::graphics::compile_profile::SamplerMinMax);
        // Before the record exists: no draw can read its MINIMUM_/MAXIMUM_
        // flag through a shader compiled without the reduction
        // (graphics/shaders/minmax_reduction.hpp).
        if (::vitreo::graphics::enable_minmax_reduction()) {
            d3d12_diag("first MINIMUM_/MAXIMUM_ sampler created (filter 0x%x): table "
                       "reductions compile in from now on", state.filter);
        }
    }
    heap->write(record, view);
}

bool Frontend::copy_few_descriptors(GuestAddr dest_start, GuestAddr dest_size, u32 count,
                                    GuestAddr src_starts, u32 heap_type) {
    constexpr u32 kFew = 64;
    if (count == 0 || count > kFew) return false;
    const usize pointer_size = m_is_64bit ? 8u : 4u;
    std::array<Byte, kFew * 8u> starts;
    GuestAddr dest = 0;
    u32 room = 1;  // Learn: a null sizes array means every range is one descriptor
    if (!m_memory.read_bytes(src_starts, starts.data(), count * pointer_size).is_ok() ||
        !read_pointer(dest_start, dest)) {
        return false;
    }
    if (dest_size != 0) {
        const auto size = m_memory.read_u32(dest_size);
        if (!size.is_ok()) return false;
        room = size.value();
    }
    DescriptorHeap* heap = nullptr;
    Descriptor* const first = cpu_descriptor(dest, &heap);
    if (first == nullptr || heap->type != heap_type ||
        room > heap->records.size() - static_cast<usize>(first - heap->records.data())) {
        return false;
    }
    std::array<const Descriptor*, kFew> from;
    for (u32 index = 0; index < count; ++index) {
        GuestAddr start = 0;
        std::memcpy(&start, starts.data() + index * pointer_size, pointer_size);
        DescriptorHeap* source = nullptr;
        from[index] = cpu_descriptor(start, &source);
        // A source in the same heap may overlap the destination.
        if (from[index] == nullptr || source->type != heap_type || source == heap) return false;
    }
    heap->write_each(first, std::min(room, count),
                     [&from](usize k) -> const Descriptor& { return *from[k]; });
    return true;
}

void Frontend::copy_descriptors(Marshaler& m) {
    // CopyDescriptors(UINT NumDestDescriptorRanges,
    //     const D3D12_CPU_DESCRIPTOR_HANDLE *pDestDescriptorRangeStarts,
    //     const UINT *pDestDescriptorRangeSizes, UINT NumSrcDescriptorRanges,
    //     const D3D12_CPU_DESCRIPTOR_HANDLE *pSrcDescriptorRangeStarts,
    //     const UINT *pSrcDescriptorRangeSizes,
    //     D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType).
    const u32 dest_ranges = m.arg32(1);
    const GuestAddr dest_starts = m.arg_ptr(2);
    const GuestAddr dest_sizes = m.arg_ptr(3);
    const u32 src_ranges = m.arg32(4);
    const GuestAddr src_starts = m.arg_ptr(5);
    const GuestAddr src_sizes = m.arg_ptr(6);
    const u32 heap_type = m.arg32(7);
    m.set_return(0);
    if (dest_ranges == 1 && src_sizes == 0 &&
        copy_few_descriptors(dest_starts, dest_sizes, src_ranges, src_starts, heap_type)) {
        return;
    }
    // One run of records in one heap.
    struct Run {
        DescriptorHeap* heap;
        Descriptor* first;
        usize count;
    };
    // A recording thread makes thousands of these calls a frame, most of
    // them a few descriptors long: its scratch keeps its storage.
    struct Scratch {
        std::vector<u8> starts;
        std::vector<u32> sizes;
        std::vector<Run> dest;
        std::vector<Run> source;
        std::vector<Descriptor> records;
    };
    static thread_local Scratch scratch;
    // The ranges of one side as runs. False: it stopped at an unreadable
    // array, a handle outside every heap or a heap of another type.
    const auto gather = [&](u32 ranges, GuestAddr starts, GuestAddr sizes, std::vector<Run>& runs) {
        runs.clear();
        const usize pointer_size = m_is_64bit ? 8u : 4u;
        for (u32 base = 0; base < ranges;) {
            const u32 batch = std::min(ranges - base, 1024u);
            scratch.starts.resize(batch * pointer_size);
            scratch.sizes.assign(batch, 1u);
            // Learn: a null sizes array means every range is one descriptor.
            if (!m_memory.read_bytes(starts + base * pointer_size,
                                     reinterpret_cast<Byte*>(scratch.starts.data()),
                                     scratch.starts.size()).is_ok() ||
                (sizes != 0 &&
                 !m_memory.read_bytes(sizes + u64{base} * 4u,
                                      reinterpret_cast<Byte*>(scratch.sizes.data()),
                                      batch * 4u).is_ok())) {
                return false;
            }
            for (u32 range = 0; range < batch; ++range) {
                GuestAddr start = 0;
                std::memcpy(&start, scratch.starts.data() + range * pointer_size, pointer_size);
                const usize size = scratch.sizes[range];
                for (usize index = 0; index < size;) {
                    DescriptorHeap* heap = nullptr;
                    Descriptor* record = cpu_descriptor(
                        start + static_cast<GuestAddr>(index) * descriptor_increment(), &heap);
                    if (record == nullptr || heap->type != heap_type) return false;
                    const usize remaining =
                        heap->records.size() - static_cast<usize>(record - heap->records.data());
                    const usize run = std::min(size - index, remaining);
                    if (!runs.empty() && runs.back().heap == heap &&
                        runs.back().first + runs.back().count == record) {
                        runs.back().count += run;
                    } else {
                        runs.push_back({heap, record, run});
                    }
                    index += run;
                }
            }
            base += batch;
        }
        return true;
    };
    auto& source = scratch.source;
    auto& dest = scratch.dest;
    if (!gather(src_ranges, src_starts, src_sizes, source)) return;
    // A bad destination range ends the copy there: the runs before it are
    // written.
    (void)gather(dest_ranges, dest_starts, dest_sizes, dest);
    // The ranges may overlap (Learn leaves overlapping source and destination
    // undefined; copying through a snapshot is one of the defined outcomes).
    const bool shared_heap = std::ranges::any_of(source, [&](const Run& from) {
        return std::ranges::any_of(dest, [&](const Run& to) { return to.heap == from.heap; });
    });
    Run whole{};
    std::span<const Run> from(source);
    if (shared_heap) {
        scratch.records.clear();
        for (const Run& run : source) {
            scratch.records.insert(scratch.records.end(), run.first, run.first + run.count);
        }
        if (scratch.records.empty()) return;
        whole = {nullptr, scratch.records.data(), scratch.records.size()};
        from = {&whole, 1};
    }
    usize at = 0;    // the source run being read, and how much of it is used
    usize used = 0;
    for (const Run& to : dest) {
        for (usize done = 0; done < to.count;) {
            while (at < from.size() && used == from[at].count) {
                ++at;
                used = 0;
            }
            if (at == from.size()) return;
            const usize run = std::min(to.count - done, from[at].count - used);
            to.heap->write(to.first + done, from[at].first + used, run);
            done += run;
            used += run;
        }
    }
}

void Frontend::copy_descriptors_simple(Marshaler& m) {
    // CopyDescriptorsSimple(UINT NumDescriptors,
    //     D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptorRangeStart,
    //     D3D12_CPU_DESCRIPTOR_HANDLE SrcDescriptorRangeStart,
    //     D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType).
    const u32 count = m.arg32(1);
    const GuestAddr dest = m.arg_ptr(2);
    const GuestAddr src = m.arg_ptr(3);
    const u32 heap_type = m.arg32(4);
    m.set_return(0);
    if (count == 0) return;

    // cpu_descriptor checked that the first record belongs to its heap.
    // Bound the whole span by that heap's remaining records before copying.
    const auto contains_span = [&](const DescriptorHeap* heap, const Descriptor* first) {
        return first != nullptr && heap->type == heap_type &&
               count <= heap->records.size() - static_cast<usize>(first - heap->records.data());
    };
    DescriptorHeap* dest_heap = nullptr;
    Descriptor* dest_first = cpu_descriptor(dest, &dest_heap);
    const bool dest_contiguous = contains_span(dest_heap, dest_first);
    if (dest_contiguous) {
        DescriptorHeap* src_heap = nullptr;
        const Descriptor* src_first = cpu_descriptor(src, &src_heap);
        // D3D12 descriptor copies exclude conflicting writes to the source.
        // A CPU-only source in a separate heap can be read straight through.
        if (contains_span(src_heap, src_first) && src_heap != dest_heap &&
            (src_heap->flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0) {
            dest_heap->write(dest_first, src_first, count);
            return;
        }
    }

    std::vector<Descriptor> source;
    source.reserve(count);
    for (u32 index = 0; index < count; ++index) {
        DescriptorHeap* heap = nullptr;
        const Descriptor* record = cpu_descriptor(
            src + static_cast<GuestAddr>(index) * descriptor_increment(), &heap);
        if (record == nullptr || heap->type != heap_type) return;
        source.push_back(*record);
    }
    // One contiguous run in one heap (the usual case): one write, one lock.
    if (dest_contiguous) {
        dest_heap->write(dest_first, source.data(), count);
        return;
    }
    for (u32 index = 0; index < count; ++index) {
        DescriptorHeap* heap = nullptr;
        Descriptor* record = cpu_descriptor(
            dest + static_cast<GuestAddr>(index) * descriptor_increment(),
            &heap);
        if (record == nullptr || heap->type != heap_type) return;
        heap->write(record, source[index]);
    }
}

}  // namespace vitreo::winapi::d3d12
