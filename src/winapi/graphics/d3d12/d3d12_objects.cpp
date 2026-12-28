// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_objects.cpp
/// @brief The D3D12 object model: guest interface storage, vtables,
/// QueryInterface / AddRef / Release, ID3D12Object private data and names,
/// ID3D12DeviceChild::GetDevice, and dispatch of every vtable slot.

#include "winapi/graphics/d3d12/d3d12_internal.hpp"
#include "winapi/graphics/d3d12/d3d12_switches.hpp"
#include "winapi/graphics/common/frame_hold.hpp"
#include "winapi/graphics/common/gpu_event_signaler.hpp"
#include "winapi/graphics/dxgi/dxgi.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace vitreo::winapi::inline d3d12 {
namespace {

/// Guest bytes per COM object: the vtable pointer, padded. Nothing reads past
/// it -- the interface is opaque to the guest -- and a D3D12 frame loop
/// creates and destroys objects continuously, so it is kept small and freed
/// addresses are recycled.
constexpr usize OBJECT_BYTES = 16;
/// Object storage grows in chunks; a title holds tens of thousands of
/// resources and descriptor heaps.
constexpr usize OBJECT_CHUNK_BYTES = 0x100000;
constexpr GuestAddr OBJECT_REGION_HINT = 0x64000000ull;

/// The interfaces each kind answers QueryInterface for, from the SDK
/// inheritance chains (d3d12.h: ID3D12DeviceChild : ID3D12Object,
/// ID3D12Pageable : ID3D12DeviceChild, ID3D12Heap / Resource / DescriptorHeap /
/// QueryHeap / CommandSignature / CommandQueue / PipelineState / Fence /
/// CommandAllocator : ID3D12Pageable, ID3D12RootSignature / CommandList :
/// ID3D12DeviceChild). Each newer interface version is listed only once every
/// slot it adds is implemented or fails the documented way.
constexpr Guid DEVICE_IIDS[] = {
    kIID_IUnknown,       IID_ID3D12OBJECT,   IID_ID3D12DEVICE,
    IID_ID3D12DEVICE1,  IID_ID3D12DEVICE2,  IID_ID3D12DEVICE3,
    IID_ID3D12DEVICE4,  IID_ID3D12DEVICE5,  IID_ID3D12DEVICE6,
    IID_ID3D12DEVICE7,  IID_ID3D12DEVICE8,  IID_ID3D12DEVICE9,
    IID_ID3D12DEVICE10, IID_ID3D12DEVICE11, IID_ID3D12DEVICE12,
    IID_ID3D12DEVICE13, IID_ID3D12DEVICE14};
constexpr Guid QUEUE_IIDS[] = {kIID_IUnknown, IID_ID3D12OBJECT,
                                    IID_ID3D12DEVICECHILD, IID_ID3D12PAGEABLE,
                                    IID_ID3D12COMMANDQUEUE};
constexpr Guid ALLOCATOR_IIDS[] = {
    kIID_IUnknown, IID_ID3D12OBJECT, IID_ID3D12DEVICECHILD, IID_ID3D12PAGEABLE,
    IID_ID3D12COMMANDALLOCATOR};
constexpr Guid FENCE_IIDS[] = {kIID_IUnknown, IID_ID3D12OBJECT,
                                    IID_ID3D12DEVICECHILD, IID_ID3D12PAGEABLE,
                                    IID_ID3D12FENCE, IID_ID3D12FENCE1};
constexpr Guid LIST_IIDS[] = {
    kIID_IUnknown,
    IID_ID3D12OBJECT,
    IID_ID3D12DEVICECHILD,
    IID_ID3D12COMMANDLIST,
    IID_ID3D12GRAPHICSCOMMANDLIST,
    IID_ID3D12GRAPHICSCOMMANDLIST1,
    IID_ID3D12GRAPHICSCOMMANDLIST2,
    IID_ID3D12GRAPHICSCOMMANDLIST3,
    IID_ID3D12GRAPHICSCOMMANDLIST4,
    IID_ID3D12GRAPHICSCOMMANDLIST5,
    IID_ID3D12GRAPHICSCOMMANDLIST6,
    IID_ID3D12GRAPHICSCOMMANDLIST7,
    IID_ID3D12GRAPHICSCOMMANDLIST8,
    IID_ID3D12GRAPHICSCOMMANDLIST9,
    IID_ID3D12GRAPHICSCOMMANDLIST10};
constexpr Guid HEAP_IIDS[] = {kIID_IUnknown, IID_ID3D12OBJECT,
                                   IID_ID3D12DEVICECHILD, IID_ID3D12PAGEABLE,
                                   IID_ID3D12HEAP, IID_ID3D12HEAP1};
constexpr Guid RESOURCE_IIDS[] = {
    kIID_IUnknown,    IID_ID3D12OBJECT,    IID_ID3D12DEVICECHILD,
    IID_ID3D12PAGEABLE, IID_ID3D12RESOURCE, IID_ID3D12RESOURCE1,
    IID_ID3D12RESOURCE2};
constexpr Guid DESCRIPTOR_HEAP_IIDS[] = {
    kIID_IUnknown, IID_ID3D12OBJECT, IID_ID3D12DEVICECHILD, IID_ID3D12PAGEABLE,
    IID_ID3D12DESCRIPTORHEAP};
constexpr Guid QUERY_HEAP_IIDS[] = {
    kIID_IUnknown, IID_ID3D12OBJECT, IID_ID3D12DEVICECHILD, IID_ID3D12PAGEABLE,
    IID_ID3D12QUERYHEAP};
constexpr Guid SIGNATURE_IIDS[] = {
    kIID_IUnknown, IID_ID3D12OBJECT, IID_ID3D12DEVICECHILD, IID_ID3D12PAGEABLE,
    IID_ID3D12COMMANDSIGNATURE};
constexpr Guid ROOT_IIDS[] = {kIID_IUnknown, IID_ID3D12OBJECT,
                                   IID_ID3D12DEVICECHILD,
                                   IID_ID3D12ROOTSIGNATURE};
constexpr Guid PSO_IIDS[] = {kIID_IUnknown, IID_ID3D12OBJECT,
                                  IID_ID3D12DEVICECHILD, IID_ID3D12PAGEABLE,
                                  IID_ID3D12PIPELINESTATE};

template <usize N>
[[nodiscard]] bool listed(const Guid (&list)[N], const Guid& iid) {
    return std::any_of(std::begin(list), std::end(list),
                       [&](const Guid& g) { return g == iid; });
}

}  // namespace

// =============================================================================
// Guest storage
// =============================================================================

bool Frontend::write_pointer(GuestAddr address, GuestAddr value) {
    return m_is_64bit
               ? m_memory.write_u64(address, value).is_ok()
               : m_memory.write_u32(address, static_cast<u32>(value)).is_ok();
}

bool Frontend::read_pointer(GuestAddr address, GuestAddr& value) const {
    if (m_is_64bit) {
        const auto read = m_memory.read_u64(address);
        if (!read.is_ok()) return false;
        value = read.value();
        return true;
    }
    const auto read = m_memory.read_u32(address);
    if (!read.is_ok()) return false;
    value = read.value();
    return true;
}

bool Frontend::read_guid(GuestAddr address, Guid& out) const {
    if (address == 0) return false;
    return m_memory.read_bytes(address, reinterpret_cast<Byte*>(&out), sizeof(out)).is_ok();
}

u32 Frontend::read_u32(GuestAddr address) const {
    const auto value = m_memory.read_u32(address);
    return value.is_ok() ? value.value() : 0u;
}

u64 Frontend::read_u64(GuestAddr address) const {
    const auto value = m_memory.read_u64(address);
    return value.is_ok() ? value.value() : 0u;
}

float Frontend::read_f32(GuestAddr address) const {
    const u32 bits = read_u32(address);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

bool Frontend::ensure_vtables() {
    if (m_vtables_ready) return true;
    const usize pointer_size = m_is_64bit ? 8u : 4u;
    usize bytes = 0;
    for (usize table = 0; table < INTERFACE_TABLE_COUNT; ++table) {
        bytes += INTERFACE_TABLES[table].method_count * pointer_size;
    }
    bytes = (bytes + 0xFFFFu) & ~usize{0xFFFFu};
    GuestAddr base = m_vtables[0] != 0 ? m_vtables[0] : 0;
    if (base == 0) {
        base = m_memory.map_first_fit(OBJECT_REGION_HINT, bytes,
                                      MemoryProtection::ReadWrite);
        if (base == 0) return false;
        GuestAddr cursor = base;
        for (usize table = 0; table < INTERFACE_TABLE_COUNT; ++table) {
            m_vtables[table] = cursor;
            cursor += INTERFACE_TABLES[table].method_count * pointer_size;
        }
    }
    // A zero thunk would leave a null vtable entry, which is a guest call to
    // address zero. Refuse the whole table rather than serve a hole.
    for (usize table = 0; table < INTERFACE_TABLE_COUNT; ++table) {
        const usize count = INTERFACE_TABLES[table].method_count;
        if (m_thunks[table].size() != count) return false;
        for (usize slot = 0; slot < count; ++slot) {
            if (m_thunks[table][slot] == 0 ||
                !write_pointer(m_vtables[table] + slot * pointer_size,
                               m_thunks[table][slot])) {
                return false;
            }
        }
    }
    m_vtables_ready = true;
    return true;
}

GuestAddr Frontend::allocate_interface(usize table) {
    if (!ensure_vtables() || table >= INTERFACE_TABLE_COUNT) return 0;
    GuestAddr address = 0;
    if (!m_free_objects.empty()) {
        address = m_free_objects.back();
        m_free_objects.pop_back();
    } else {
        if (m_next_object == 0 ||
            m_next_object + OBJECT_BYTES > m_object_limit) {
            const GuestAddr chunk = m_memory.map_first_fit(
                OBJECT_REGION_HINT, OBJECT_CHUNK_BYTES,
                MemoryProtection::ReadWrite);
            if (chunk == 0) return 0;
            m_object_chunks.push_back(chunk);
            m_next_object = chunk;
            m_object_limit = chunk + OBJECT_CHUNK_BYTES;
        }
        address = m_next_object;
        m_next_object += OBJECT_BYTES;
    }
    if (!write_pointer(address, m_vtables[table])) return 0;
    return address;
}

void Frontend::free_interface(GuestAddr address) {
    if (address == 0) return;
    // Null the vtable pointer, so a guest that uses the interface after its
    // last Release calls address zero and faults at the mistake rather than
    // dispatching into whichever object was handed out next.
    (void)write_pointer(address, 0);
    m_free_objects.push_back(address);
}

GuestAddr Frontend::publish(std::unique_ptr<Object> object) {
    const GuestAddr address = allocate_interface(table_for(object->kind));
    if (address == 0) return 0;
    object->address = address;
    object->serial = m_next_serial++;
    const bool queue = object->kind == Kind::CommandQueue;
    const u64 serial = object->serial;
    if (object->kind == Kind::Resource) {
        note_resource(static_cast<Resource&>(*object));
    }
    m_objects.emplace(address, std::move(object));
    if (queue) m_command_queues.emplace_back(address, serial);
    return address;
}

void Frontend::add_device_ref(GuestAddr device) {
    if (Device* owner = find<Device>(device, Kind::Device)) add_ref(*owner);
}

u32 Frontend::release(GuestAddr address) {
    const auto entry = m_objects.find(address);
    if (entry == m_objects.end()) return 0;
    Object& object = *entry->second;
    if (object.ref_count == 0) return 0;
    if (--object.ref_count > 0) return object.ref_count;
    finish_release(entry);
    return 0;
}

void Frontend::finish_release(
    std::unordered_map<GuestAddr, std::unique_ptr<Object>>::iterator entry) {
    const GuestAddr address = entry->first;
    std::unique_ptr<Object> owned = std::move(entry->second);
    m_objects.erase(entry);
    if (owned->kind == Kind::CommandQueue) {
        std::erase(m_command_queues, std::pair{address, owned->serial});
        const auto& pending = static_cast<CommandQueue&>(*owned).pending;
        const auto exclusive = std::count_if(pending.begin(), pending.end(), [](const auto& op) {
            return op.op == CommandQueue::Pending::Op::Present ||
                   op.op == CommandQueue::Pending::Op::TileMappings;
        });
        if (exclusive != 0) m_exclusive_queue_ops.fetch_sub(static_cast<u32>(exclusive));
        // Held Waits leave with the queue (FenceTimeline::queued_waits).
        for (const auto& op : pending) {
            if (op.op != CommandQueue::Pending::Op::Wait) continue;
            if (Fence* fence = find_serial<Fence>(op.fence, op.fence_serial, Kind::Fence)) {
                fence->timeline->queued_waits.fetch_sub(1, std::memory_order_relaxed);
            }
        }
    }
    ++m_objects_released;
    if (owned->kind == Kind::Resource) forget_resource(static_cast<const Resource&>(*owned));
    destroy(std::move(owned));
}

bool Frontend::try_defer_final_release(Object& object) {
    // Learn (ID3D12Object lifetime, Residency): the application keeps an
    // object alive until the GPU work referencing it completes; destroying
    // it later than its final Release is always allowed. A resource's
    // destruction edits the object map, the interface pool and its device's
    // count, which every shared caller reads without a lock, so it waits
    // for the next exclusive call. Only its memory's buffer spans (read by
    // replays) must forget it now: a buffer placed over its memory next must
    // not be bounded by its span.
    // Identity state (QueryInterface tear-offs, the destruction notifier
    // and its callbacks) changes only under the exclusive lock, so this
    // shared hold reads it stably; private data has its own mutex. Objects
    // with guest-visible destruction side effects destroy at once.
    if (object.kind != Kind::Resource ||
        !switches::d3d12::d3d12_deferred_release.enabled()) {
        return false;
    }
    if (object.notifier != 0 || !object.tearoff_pointers.empty() ||
        !object.destruction_callbacks.empty()) {
        return false;
    }
    {
        const std::lock_guard private_lock(m_private_data_mutex);
        for (const auto& [guid, pointer] : object.private_data.interfaces) {
            if (pointer != 0) return false;
        }
    }
    std::lock_guard hold(m_deferred_release_mutex);
    if (m_deferred_releases.size() >= kMaxDeferredReleases) return false;
    u32 expected = 1;
    if (!object.ref_count.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) {
        return false;
    }
    forget_resource(static_cast<const Resource&>(object));
    m_deferred_releases.push_back(object.address);
    m_has_deferred_releases.store(true, std::memory_order_release);
    return true;
}

void Frontend::reap_deferred_releases() {
    if (!m_has_deferred_releases.load(std::memory_order_acquire)) return;
    std::vector<GuestAddr> pending;
    {
        std::lock_guard hold(m_deferred_release_mutex);
        pending.swap(m_deferred_releases);
        m_has_deferred_releases.store(false, std::memory_order_release);
    }
    for (const GuestAddr address : pending) {
        const auto entry = m_objects.find(address);
        if (entry == m_objects.end()) continue;
        Object& object = *entry->second;
        if (object.ref_count.load(std::memory_order_acquire) != 0) {
            // AddRef'd after its final Release (a COM misuse): it lives on,
            // so its buffer span is back.
            if (object.kind == Kind::Resource) note_resource(static_cast<Resource&>(object));
            continue;
        }
        finish_release(entry);
    }
}

void Frontend::destroy(std::unique_ptr<Object> object) {
    const GuestAddr address = object->address;
    const GuestAddr device = object->device;
    switch (object->kind) {
    case Kind::Device:
        if (m_device == address) m_device = 0;
        break;
    case Kind::ShaderCacheSession:
        release_shader_cache_session(static_cast<ShaderCacheSession&>(*object));
        break;
    case Kind::DredSettings: {
        // A factory's settings object holds the factory.
        const GuestAddr factory = static_cast<DredSettings&>(*object).factory;
        if (factory != 0 &&
            find<DeviceFactory>(factory, Kind::DeviceFactory) != nullptr) {
            (void)release(factory);
        }
        break;
    }
    case Kind::Fence:
        // The timeline's own destructor stops the event bridge watching it,
        // once the last ID3D12Fence and NT handle sharing it are gone.
        break;
    case Kind::CommandList: {
        auto& list = static_cast<CommandList&>(*object);
        // A list destroyed while recording releases its claim on the
        // allocator, or the allocator could never be Reset again.
        if (!list.closed) {
            if (auto* allocator = find<CommandAllocator>(
                    list.allocator, Kind::CommandAllocator);
                allocator != nullptr && allocator->recording_lists > 0) {
                --allocator->recording_lists;
            }
        }
        break;
    }
    case Kind::DescriptorHeap: {
        auto& heap = static_cast<DescriptorHeap&>(*object);
        if (m_cpu_heaps.erase(heap.cpu_base) != 0) index_cpu_heap(heap, false);
        if (heap.gpu_base != 0) m_gpu_heaps.erase(heap.gpu_base);
        if (heap.cpu_base != 0) {
            (void)m_memory.unmap_region(heap.cpu_base, heap.cpu_reserved);
        }
        break;
    }
    case Kind::SwapChain: {
        // The chain's buffers, queue, factory and restrict-to output go with
        // it; the frame-latency semaphore's pending releases see it dead.
        auto& chain = static_cast<SwapChain&>(*object);
        release_swap_chain_buffers(chain);
        chain.backend.reset();
        // A dead chain holds no display mode (its last Release left it).
        if (m_presentation.dxgi != nullptr) {
            GuestAddr owner = address;
            (void)m_presentation.dxgi->exclusive_fullscreen()
                .owner.compare_exchange_strong(owner, 0);
        }
        release_dxgi_unlocked(chain.exclusive.output);
        if (chain.latency) {
            std::lock_guard<std::mutex> hold(chain.latency->mutex);
            chain.latency->alive = false;
            if (chain.latency->handle != 0 && m_presentation.close_handle) {
                m_presentation.close_handle(chain.latency->handle);
            }
            chain.latency->handle = 0;
        }
        release_dxgi_unlocked(chain.factory);
        release_dxgi_unlocked(chain.restrict_output);
        if (chain.queue != 0 &&
            find<CommandQueue>(chain.queue, Kind::CommandQueue) != nullptr) {
            (void)release(chain.queue);
        }
        break;
    }
    default:
        break;
    }
    // Private interfaces are released last, after every container mutation:
    // a guest Release may re-enter this frontend (winapi/core/guest_com.hpp).
    std::vector<GuestAddr> held;
    for (const auto& [guid, pointer] : object->private_data.interfaces) {
        if (pointer != 0) held.push_back(pointer);
    }
    const std::vector<Object::DestructionCallback> callbacks =
        std::move(object->destruction_callbacks);
    if (object->notifier != 0) {
        m_tearoffs.erase(object->notifier);
        free_interface(object->notifier);
    }
    for (const auto& [table, pointer] : object->tearoff_pointers) {
        m_tearoffs.erase(pointer);
        free_interface(pointer);
    }
    if (object->kind == Kind::StateObject) {
        auto& so = static_cast<StateObject&>(*object);
        if (so.identifiers != 0 && !m_tearing_down) {
            (void)m_memory.unmap_region(so.identifiers, so.identifier_bytes);
        }
    }
    if (object->kind == Kind::PipelineState) {
        m_build_pool.retire(std::move(object));
    } else {
        object.reset();
    }
    free_interface(address);
    // A placed resource holds no COM reference on its heap (measured,
    // d12core_facts_probe heap_addref_with_placed): only the heap's memory,
    // which the shared Memory keeps alive.
    if (device != 0) (void)release(device);
    if (m_guest_call) {
        for (const GuestAddr pointer : held) release_guest_interface(pointer);
        // ID3DDestructionNotifier: PFN_DESTRUCTION_CALLBACK(void *pData),
        // once the object is gone.
        for (const auto& callback : callbacks) {
            call_guest_unlocked([caller = m_guest_call, callback] {
                const u64 argument = callback.data;
                (void)caller(callback.function, &argument, 1);
            });
        }
    } else if (!callbacks.empty()) {
        unimplemented("ID3DDestructionNotifier",
                      "callbacks without a guest caller");
    }
}

// =============================================================================
// QueryInterface and the ID3D12Object / ID3D12DeviceChild slots
// =============================================================================

bool Frontend::answers(const Object& object, const Guid& iid) {
    switch (object.kind) {
    case Kind::Device: return listed(DEVICE_IIDS, iid);
    case Kind::CommandQueue: return listed(QUEUE_IIDS, iid);
    case Kind::CommandAllocator: return listed(ALLOCATOR_IIDS, iid);
    case Kind::Fence: return listed(FENCE_IIDS, iid);
    case Kind::CommandList: return listed(LIST_IIDS, iid);
    case Kind::Heap: return listed(HEAP_IIDS, iid);
    case Kind::Resource: return listed(RESOURCE_IIDS, iid);
    case Kind::DescriptorHeap: return listed(DESCRIPTOR_HEAP_IIDS, iid);
    case Kind::QueryHeap: return listed(QUERY_HEAP_IIDS, iid);
    case Kind::CommandSignature: return listed(SIGNATURE_IIDS, iid);
    case Kind::RootSignature: return listed(ROOT_IIDS, iid);
    case Kind::PipelineState: return listed(PSO_IIDS, iid);
    case Kind::SdkConfiguration:
        // Measured (a01c sdkconfig): QI(SDKConfiguration) is the same
        // object; QI(Device) E_NOINTERFACE.
        return iid == kIID_IUnknown ||
               iid == IID_ID3D12SDKCONFIGURATION ||
               iid == IID_ID3D12SDKCONFIGURATION1;
    case Kind::DeviceFactory:
        return iid == kIID_IUnknown ||
               iid == IID_ID3D12DEVICEFACTORY;
    case Kind::PipelineLibrary:
        // Measured (a01 qi_child pipeline-library): not ID3D12Pageable.
        return iid == kIID_IUnknown ||
               iid == IID_ID3D12OBJECT ||
               iid == IID_ID3D12DEVICECHILD ||
               iid == IID_ID3D12PIPELINELIBRARY ||
               iid == IID_ID3D12PIPELINELIBRARY1;
    case Kind::StateObject:
        // Measured (a12 state_object): ID3D12Pageable.
        return iid == kIID_IUnknown ||
               iid == IID_ID3D12OBJECT ||
               iid == IID_ID3D12DEVICECHILD ||
               iid == IID_ID3D12PAGEABLE ||
               iid == IID_ID3D12STATEOBJECT;
    case Kind::LifetimeTracker:
        // Measured (a12 lifetime): not ID3D12Pageable.
        return iid == kIID_IUnknown ||
               iid == IID_ID3D12OBJECT ||
               iid == IID_ID3D12DEVICECHILD ||
               iid == IID_ID3D12LIFETIMETRACKER;
    case Kind::ShaderCacheSession:
        return iid == kIID_IUnknown ||
               iid == IID_ID3D12OBJECT ||
               iid == IID_ID3D12DEVICECHILD ||
               iid == IID_ID3D12SHADERCACHESESSION;
    case Kind::DredSettings:
        // Measured (a01c dred): QI(Settings) from Settings2 is the same
        // object.
        return iid == kIID_IUnknown ||
               iid == IID_ID3D12DEVICEREMOVEDEXTENDEDDATASETTINGS ||
               iid == IID_ID3D12DEVICEREMOVEDEXTENDEDDATASETTINGS1 ||
               iid == IID_ID3D12DEVICEREMOVEDEXTENDEDDATASETTINGS2;
    case Kind::SwapChain:
        return iid == kIID_IUnknown || iid == IID_IDXGIOBJECT ||
               iid == IID_IDXGIDEVICESUBOBJECT ||
               iid == IID_IDXGISWAPCHAIN ||
               iid == IID_IDXGISWAPCHAIN1 ||
               iid == IID_IDXGISWAPCHAIN2 ||
               iid == IID_IDXGISWAPCHAIN3 ||
               iid == IID_IDXGISWAPCHAIN4;
    }
    return false;
}

Object* Frontend::find_staged_object(GuestAddr address) {
    std::lock_guard lock(m_staged_object_mutex);
    const auto entry = m_staged_objects.find(address);
    return entry != m_staged_objects.end() ? entry->second.get() : nullptr;
}

void Frontend::merge_staged_objects() {
    if (m_has_retired_spans.load(std::memory_order_acquire)) {
        // Exclusive: nobody reads them any more.
        std::lock_guard<std::mutex> hold(m_buffer_spans_mutex);
        m_retired_spans.clear();
        m_has_retired_spans.store(false, std::memory_order_relaxed);
    }
    if (!m_has_staged_objects.load(std::memory_order_acquire)) return;
    // Exclusive ownership has drained even the shared callers that can
    // use the staged map. The main map can now take its nodes directly.
    m_objects.merge(m_staged_objects);
    if (m_has_staged_va_ranges.load(std::memory_order_acquire)) {
        m_va_ranges.merge(m_staged_va_ranges);
        m_has_staged_va_ranges.store(false, std::memory_order_release);
    }
    m_has_staged_objects.store(false, std::memory_order_release);
}

u32 Frontend::return_new_object(std::unique_ptr<Object> object,
                                GuestAddr iid_address, GuestAddr out_address,
                                bool staged) {
    Guid iid{};
    if (!read_guid(iid_address, iid)) return E_INVALIDARG;
    if (!answers(*object, iid)) return E_NOINTERFACE;
    const GuestAddr device = object->device;
    if (staged) {
        auto* const owner = find<Device>(device, Kind::Device);
        std::lock_guard lock(m_staged_object_mutex);
        const GuestAddr address = allocate_interface(table_for(object->kind));
        if (address == 0) return E_OUTOFMEMORY;
        object->address = address;
        object->serial = m_next_serial++;
        if (!write_pointer(out_address, address)) {
            free_interface(address);
            return E_POINTER;
        }
        // The guest reads its result after the call returns. Publish the
        // child and retain its device before releasing the Shared hold.
        if (owner != nullptr) add_ref(*owner);
        if (object->kind == Kind::Resource) note_resource(static_cast<Resource&>(*object));
        m_staged_objects.emplace(address, std::move(object));
        m_has_staged_objects.store(true, std::memory_order_release);
        return S_OK;
    }
    const GuestAddr address = publish(std::move(object));
    if (address == 0) return E_OUTOFMEMORY;
    // Every device child holds a reference on its device, released when the
    // child is destroyed (Frontend::destroy).
    if (device != 0) add_device_ref(device);
    if (!write_pointer(out_address, address)) {
        (void)release(address);
        return E_POINTER;
    }
    return S_OK;
}

bool Frontend::common_method(Marshaler& m, usize slot, Object& object) {
    switch (slot) {
    case 0: {  // QueryInterface(REFIID riid, void **ppvObject)
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) {
            m.set_return(E_POINTER);
            return true;
        }
        Guid iid{};
        const GuestAddr answer =
            read_guid(m.arg_ptr(1), iid) ? query_interface(object, iid) : 0;
        (void)write_pointer(out, answer);
        m.set_return(answer != 0 ? S_OK : E_NOINTERFACE);
        return true;
    }
    case 1:
        add_ref(object);
        m.set_return(object.ref_count);
        return true;
    case 2:
        m.set_return(release(object.address));
        return true;
    case 3:
        m.set_return(get_private_data(m, object));
        return true;
    case 4:
        m.set_return(set_private_data(m, object));
        return true;
    case 5:
        m.set_return(set_private_data_interface(m, object));
        return true;
    case 6:
        m.set_return(set_name(m, object));
        return true;
    case 7: {
        if (object.kind == Kind::Device) return false;
        // ID3D12DeviceChild::GetDevice(REFIID riid, void **ppvDevice).
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) {
            m.set_return(E_POINTER);
            return true;
        }
        (void)write_pointer(out, 0);
        Device* device = find<Device>(object.device, Kind::Device);
        Guid iid{};
        if (device == nullptr) {
            m.set_return(E_FAIL);
            return true;
        }
        const GuestAddr answer =
            read_guid(m.arg_ptr(1), iid) ? query_interface(*device, iid) : 0;
        (void)write_pointer(out, answer);
        m.set_return(answer != 0 ? S_OK : E_NOINTERFACE);
        return true;
    }
    default:
        return false;
    }
}

GuestAddr Frontend::query_interface(Object& object, const Guid& iid) {
    if (iid == IID_ID3DDESTRUCTIONNOTIFIER) {
        // Every D3D12 object answers it (measured, a01 qi_device / qi_child),
        // through a tear-off: a second pointer whose IUnknown is the
        // object's.
        if (object.notifier == 0) {
            object.notifier =
                allocate_interface(table_index("DestructionNotifier"));
            if (object.notifier == 0) return 0;
            m_tearoffs.emplace(object.notifier, object.address);
        }
        add_ref(object);
        return object.notifier;
    }
    if (const usize table = tearoff_table(object, iid);
        table != INTERFACE_TABLE_COUNT) {
        const GuestAddr pointer = tearoff(object, table);
        if (pointer == 0) return 0;
        add_ref(object);
        return pointer;
    }
    if (!answers(object, iid)) return 0;
    add_ref(object);
    return object.address;
}

usize Frontend::tearoff_table(const Object& object, const Guid& iid) {
    // Interfaces measured as answered beside the object's own (a01 qi_device,
    // qi_child; a01c factory QI(DeviceConfiguration)), served through a
    // second pointer: their vtables are not the object's.
    switch (object.kind) {
    case Kind::Device:
        if (iid == IID_ID3D12DEVICEREMOVEDEXTENDEDDATA ||
            iid == IID_ID3D12DEVICEREMOVEDEXTENDEDDATA1 ||
            iid == IID_ID3D12DEVICEREMOVEDEXTENDEDDATA2) {
            return table_index("Dred");
        }
        if (iid == IID_ID3D12DEVICETOOLS ||
            iid == IID_ID3D12DEVICETOOLS1) {
            return table_index("DeviceTools");
        }
        if (iid == IID_ID3D12DEVICECONFIGURATION ||
            iid == IID_ID3D12DEVICECONFIGURATION1) {
            return table_index("DeviceConfiguration");
        }
        if (iid == IID_ID3D12COMPATIBILITYDEVICE) {
            return table_index("CompatibilityDevice");
        }
        break;
    case Kind::DeviceFactory:
        if (iid == IID_ID3D12DEVICECONFIGURATION ||
            iid == IID_ID3D12DEVICECONFIGURATION1) {
            return table_index("DeviceConfiguration");
        }
        break;
    case Kind::Heap:
    case Kind::Resource:
        if (iid == IID_ID3D12PAGEABLETOOLS) {
            return table_index("PageableTools");
        }
        break;
    case Kind::StateObject:
        // Measured (a12 state_object): every state object answers it.
        if (iid == IID_ID3D12STATEOBJECTPROPERTIES ||
            iid == IID_ID3D12STATEOBJECTPROPERTIES1) {
            return table_index("StateObjectProperties");
        }
        break;
    default:
        break;
    }
    return INTERFACE_TABLE_COUNT;
}

GuestAddr Frontend::tearoff(Object& object, usize table) {
    for (const auto& [owned, pointer] : object.tearoff_pointers) {
        if (owned == table) return pointer;
    }
    const GuestAddr pointer = allocate_interface(table);
    if (pointer == 0) return 0;
    object.tearoff_pointers.emplace_back(table, pointer);
    m_tearoffs.emplace(pointer, object.address);
    return pointer;
}

void Frontend::tearoff_method(Marshaler& m, Object& owner, usize table,
                              usize slot) {
    // IUnknown is the owner's: one identity, one reference count.
    if (slot <= 2) {
        (void)common_method(m, slot, owner);
        return;
    }
    if (table == table_index("Dred")) {
        dred_method(m, static_cast<Device&>(owner), slot);
    } else if (table == table_index("DeviceTools")) {
        device_tools_method(m, static_cast<Device&>(owner), slot);
    } else if (table == table_index("DeviceConfiguration")) {
        device_configuration_method(m, owner, slot);
    } else if (table == table_index("CompatibilityDevice")) {
        compatibility_device_method(m, static_cast<Device&>(owner), slot);
    } else if (table == table_index("PageableTools")) {
        pageable_tools_method(m, owner, slot);
    } else if (table == table_index("StateObjectProperties")) {
        state_object_properties_method(m, static_cast<StateObject&>(owner), slot);
    } else {
        unimplemented("tear-off", INTERFACE_TABLES[table].export_name);
        m.set_return(E_NOTIMPL);
    }
}

void Frontend::notifier_method(Marshaler& m, Object& owner, usize slot) {
    switch (slot) {
    case DestructionNotifierSlot::QueryInterface: {
        const GuestAddr out = m.arg_ptr(2);
        if (out == 0) {
            m.set_return(E_POINTER);
            return;
        }
        Guid iid{};
        const GuestAddr answer =
            read_guid(m.arg_ptr(1), iid) ? query_interface(owner, iid) : 0;
        (void)write_pointer(out, answer);
        m.set_return(answer != 0 ? S_OK : E_NOINTERFACE);
        return;
    }
    case DestructionNotifierSlot::AddRef:
        add_ref(owner);
        m.set_return(owner.ref_count);
        return;
    case DestructionNotifierSlot::Release:
        m.set_return(release(owner.address));
        return;
    case DestructionNotifierSlot::RegisterDestructionCallback: {
        // RegisterDestructionCallback(PFN_DESTRUCTION_CALLBACK callbackFn,
        //     void *pData, UINT *pCallbackID).
        const GuestAddr function = m.arg_ptr(1);
        const GuestAddr id_out = m.arg_ptr(3);
        if (function == 0) {
            m.set_return(E_INVALIDARG);
            return;
        }
        Object::DestructionCallback callback{};
        callback.id = owner.next_callback_id++;
        callback.function = function;
        callback.data = m.arg_ptr(2);
        owner.destruction_callbacks.push_back(callback);
        if (id_out != 0) (void)m_memory.write_u32(id_out, callback.id);
        m.set_return(S_OK);
        return;
    }
    case DestructionNotifierSlot::UnregisterDestructionCallback: {
        const u32 id = m.arg32(1);
        auto& list = owner.destruction_callbacks;
        const auto it = std::find_if(list.begin(), list.end(),
                                     [id](const auto& c) { return c.id == id; });
        if (it == list.end()) {
            m.set_return(E_INVALIDARG);
            return;
        }
        list.erase(it);
        m.set_return(S_OK);
        return;
    }
    default:
        m.set_return(E_NOTIMPL);
        return;
    }
}

u32 Frontend::get_private_data(Marshaler& m, Object& object) {
    // GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData).
    Guid name{};
    const GuestAddr size_address = m.arg_ptr(2);
    const GuestAddr data_address = m.arg_ptr(3);
    if (!read_guid(m.arg_ptr(1), name) || size_address == 0) {
        return E_INVALIDARG;
    }
    // Runs under the shared lock (lock_mode): the maps are read under
    // m_private_data_mutex. It stays held through an interface's AddRef so
    // a concurrent SetPrivateData cannot drop and release it first; it is
    // recursive, as that guest AddRef may come back here.
    std::unique_lock private_lock(m_private_data_mutex);
    const auto held = object.private_data.interfaces.find(name);
    if (held != object.private_data.interfaces.end()) {
        // An interface answers with a pointer and a reference the caller owns.
        const GuestAddr pointer = held->second;
        const u32 pointer_size = m_is_64bit ? 8u : 4u;
        const u32 capacity = read_u32(size_address);
        (void)m_memory.write_u32(size_address, pointer_size);
        if (data_address == 0) return S_OK;
        if (capacity < pointer_size) return DXGI_ERROR_MORE_DATA;
        if (!write_pointer(data_address, pointer)) return E_INVALIDARG;
        if (pointer != 0 && m_guest_call) {
            (void)guest_com_add_ref(m_memory, m_is_64bit, m_guest_call, pointer);
        }
        return S_OK;
    }
    if (name == WKPDID_D3D12UNIQUEOBJECTID &&
        object.private_data.bytes.find(name) ==
            object.private_data.bytes.end()) {
        // The object's serial: 64 bits, unique for the process's lifetime
        // and never reused, which is what the id promises.
        const u32 capacity = read_u32(size_address);
        (void)m_memory.write_u32(size_address, 8);
        if (data_address == 0) return S_OK;
        if (capacity < 8) return DXGI_ERROR_MORE_DATA;
        return m_memory.write_u64(data_address, object.serial).is_ok()
                   ? S_OK
                   : E_INVALIDARG;
    }
    const auto value = object.private_data.bytes.find(name);
    if (value == object.private_data.bytes.end()) {
        (void)m_memory.write_u32(size_address, 0);
        return DXGI_ERROR_NOT_FOUND;
    }
    const u32 capacity = read_u32(size_address);
    const u32 required = static_cast<u32>(value->second.size());
    (void)m_memory.write_u32(size_address, required);
    if (data_address == 0) return S_OK;
    if (capacity < required) return DXGI_ERROR_MORE_DATA;
    if (required != 0 &&
        m_memory.write_bytes(data_address, value->second.data(), required)
            .is_err()) {
        return E_INVALIDARG;
    }
    return S_OK;
}

u32 Frontend::set_private_data(Marshaler& m, Object& object) {
    // SetPrivateData(REFGUID guid, UINT DataSize, const void *pData).
    Guid name{};
    const u32 size = m.arg32(2);
    const GuestAddr data = m.arg_ptr(3);
    if (!read_guid(m.arg_ptr(1), name)) return E_INVALIDARG;
    std::vector<u8> bytes;
    if (data != 0) {
        bytes.resize(size);
        if (size != 0 &&
            m_memory.read_bytes(data, bytes.data(), bytes.size()).is_err()) {
            return E_INVALIDARG;
        }
    }
    GuestAddr dropped = 0;
    u32 result = S_OK;
    {
        // Runs under the shared lock (lock_mode).
        const std::lock_guard private_lock(m_private_data_mutex);
        if (const auto held = object.private_data.interfaces.find(name);
            held != object.private_data.interfaces.end()) {
            dropped = held->second;
            object.private_data.interfaces.erase(held);
        }
        if (data == 0) {
            // Learn: "If pData is NULL, DataSize must also be 0, and any data
            // previously associated with the specified guid will be destroyed."
            const bool had = object.private_data.bytes.erase(name) != 0;
            result = had || dropped != 0 ? S_OK : S_FALSE;
        } else {
            object.private_data.bytes.insert_or_assign(name, std::move(bytes));
        }
    }
    if (dropped != 0 && m_guest_call) release_guest_interface(dropped);
    return result;
}

u32 Frontend::set_private_data_interface(Marshaler& m, Object& object) {
    // SetPrivateDataInterface(REFGUID guid, const IUnknown *pData).
    Guid name{};
    if (!read_guid(m.arg_ptr(1), name)) return E_INVALIDARG;
    const GuestAddr pointer = m.arg_ptr(2);
    if (!m_guest_call) {
        // Keeping the pointer without the AddRef the contract requires would
        // leave this object holding a reference it never took.
        unimplemented("ID3D12Object::SetPrivateDataInterface",
                      "no guest caller to AddRef the interface");
        return E_NOTIMPL;
    }
    // AddRef first: the new and old pointers may be the same.
    if (pointer != 0) {
        (void)guest_com_add_ref(m_memory, m_is_64bit, m_guest_call, pointer);
    }
    GuestAddr previous = 0;
    {
        const std::lock_guard private_lock(m_private_data_mutex);
        if (const auto held = object.private_data.interfaces.find(name);
            held != object.private_data.interfaces.end()) {
            previous = held->second;
        }
        object.private_data.interfaces.insert_or_assign(name, pointer);
        object.private_data.bytes.erase(name);
    }
    if (previous != 0) release_guest_interface(previous);
    return S_OK;
}

void Frontend::call_guest_unlocked(std::function<void()> call) {
    if (m_lock.depth() == 0) {
        call();
        return;
    }
    t_deferred_guest_calls.push_back({this, std::move(call)});
}

void Frontend::run_deferred_guest_calls() {
    // Taken out first: a call that re-enters the frontend runs what it
    // defers itself when its own hold ends, before the rest of these.
    std::vector<std::function<void()>> calls;
    std::vector<DeferredGuestCall> others;
    for (DeferredGuestCall& deferred : t_deferred_guest_calls) {
        if (deferred.frontend == this) {
            calls.push_back(std::move(deferred.call));
        } else {
            others.push_back(std::move(deferred));
        }
    }
    t_deferred_guest_calls = std::move(others);
    for (const auto& call : calls) call();
}

void Frontend::release_guest_interface(GuestAddr pointer) {
    call_guest_unlocked([this, caller = m_guest_call, pointer] {
        (void)guest_com_release(m_memory, m_is_64bit, caller, pointer);
    });
}

void Frontend::release_dxgi_unlocked(GuestAddr object) {
    if (object == 0 || m_presentation.dxgi == nullptr) return;
    call_guest_unlocked([dxgi = m_presentation.dxgi, object] {
        dxgi->release_dxgi_object(object);
    });
}

u32 Frontend::set_name(Marshaler& m, Object& object) {
    // SetName(LPCWSTR Name). Learn: equivalent to SetPrivateData with
    // WKPDID_D3DDebugObjectNameW and the string, including its terminator.
    const GuestAddr name = m.arg_ptr(1);
    std::vector<u8> bytes;
    if (name != 0) {
        for (u32 index = 0; index < 4096; ++index) {
            const auto unit = m_memory.read_u16(name + index * 2);
            if (!unit.is_ok()) return E_INVALIDARG;
            bytes.push_back(static_cast<u8>(unit.value() & 0xFF));
            bytes.push_back(static_cast<u8>(unit.value() >> 8));
            if (unit.value() == 0) break;
        }
        const std::lock_guard private_lock(m_private_data_mutex);
        object.private_data.bytes.insert_or_assign(WKPDID_D3DDEBUGOBJECTNAMEW,
                                                   std::move(bytes));
    } else {
        const std::lock_guard private_lock(m_private_data_mutex);
        object.private_data.bytes.erase(WKPDID_D3DDEBUGOBJECTNAMEW);
    }
    return S_OK;
}

// =============================================================================
// Dispatch
// =============================================================================

namespace {

/// VITREO_D3D12_PROFILE: the API family a method belongs to.
[[nodiscard]] ::vitreo::graphics::frame_profile::Time api_family(Kind kind, usize slot) {
    using T = ::vitreo::graphics::frame_profile::Time;
    switch (kind) {
    case Kind::CommandList:
    case Kind::CommandAllocator:
        return T::ApiRecord;
    case Kind::CommandQueue:
        if (slot == CommandQueueSlot::ExecuteCommandLists) return T::ApiExecute;
        if (slot == CommandQueueSlot::Signal || slot == CommandQueueSlot::Wait) {
            return T::ApiSync;
        }
        return T::ApiOther;
    case Kind::Fence:
        return T::ApiSync;
    case Kind::SwapChain:
        return slot == SwapChainSlot::Present || slot == SwapChainSlot::Present1
                   ? T::ApiPresent
                   : T::ApiOther;
    case Kind::PipelineLibrary:
    case Kind::StateObject:
        return T::ApiPso;
    case Kind::Resource:
    case Kind::Heap:
    case Kind::DescriptorHeap:
        return T::ApiResource;
    case Kind::Device:
        switch (slot) {
        case DeviceSlot::CreateGraphicsPipelineState:
        case DeviceSlot::CreateComputePipelineState:
        case DeviceSlot::CreatePipelineState:
        case DeviceSlot::CreatePipelineLibrary:
        case DeviceSlot::CreateStateObject:
        case DeviceSlot::AddToStateObject:
        case DeviceSlot::CreateRootSignature:
            return T::ApiPso;
        case DeviceSlot::CreateConstantBufferView:
        case DeviceSlot::CreateShaderResourceView:
        case DeviceSlot::CreateUnorderedAccessView:
        case DeviceSlot::CreateRenderTargetView:
        case DeviceSlot::CreateDepthStencilView:
        case DeviceSlot::CreateSampler:
        case DeviceSlot::CopyDescriptors:
        case DeviceSlot::CopyDescriptorsSimple:
        case DeviceSlot::CreateCommittedResource:
        case DeviceSlot::CreateHeap:
        case DeviceSlot::CreatePlacedResource:
        case DeviceSlot::CreateReservedResource:
        case DeviceSlot::CreateDescriptorHeap:
            return T::ApiResource;
        case DeviceSlot::CreateCommandList:
        case DeviceSlot::CreateCommandAllocator:
            return T::ApiRecord;
        case DeviceSlot::SetEventOnMultipleFenceCompletion:
            return T::ApiSync;
        default:
            return T::ApiOther;
        }
    default:
        return T::ApiOther;
    }
}

/// The frontend lock mode a method takes (the lock map, d3d12_lock.hpp).
/// Decided from the interface table and slot alone, before the object is
/// looked up. A tear-off's table is never one of these, so tear-offs are
/// exclusive.
[[nodiscard]] FrontendRwLock::Mode lock_mode(usize table, usize slot) {
    using Mode = FrontendRwLock::Mode;
    // ID3D12Object::GetPrivateData (3), SetPrivateData (4) and SetName (6)
    // read or write only the object's own private data, under
    // Frontend::m_private_data_mutex; the shared hold keeps the object
    // alive. SetPrivateDataInterface (5) AddRefs guest code: exclusive.
    // IDXGIObject (the swap chain) and the IUnknown-only configuration
    // objects number their slots differently and stay below.
    if ((slot == 3 || slot == 4 || slot == 6) &&
        (table == table_for(Kind::Device) || table == table_for(Kind::CommandQueue) ||
         table == table_for(Kind::CommandAllocator) || table == table_for(Kind::Fence) ||
         table == table_for(Kind::CommandList) || table == table_for(Kind::Heap) ||
         table == table_for(Kind::Resource) || table == table_for(Kind::DescriptorHeap) ||
         table == table_for(Kind::QueryHeap) ||
         table == table_for(Kind::CommandSignature) ||
         table == table_for(Kind::RootSignature) ||
         table == table_for(Kind::PipelineState) ||
         table == table_for(Kind::PipelineLibrary) ||
         table == table_for(Kind::ShaderCacheSession) ||
         table == table_for(Kind::StateObject) ||
         table == table_for(Kind::LifetimeTracker))) {
        return Mode::Shared;
    }
    // ID3D12Object / ID3D12DeviceChild slots (QueryInterface .. GetDevice)
    // touch reference counts and private data: exclusive everywhere.
    if (table == table_for(Kind::CommandList)) {
        return slot >= GraphicsCommandListSlot::GetType ? Mode::Recording
                                                        : Mode::Exclusive;
    }
    if (table == table_for(Kind::CommandAllocator)) {
        return slot == CommandAllocatorSlot::Reset ? Mode::Recording
                                                   : Mode::Exclusive;
    }
    if (table == table_for(Kind::DescriptorHeap)) {
        return slot >= DescriptorHeapSlot::GetDesc ? Mode::Shared
                                                   : Mode::Exclusive;
    }
    if (table == table_for(Kind::Resource)) {
        // The description is immutable after resource creation. A shared
        // hold protects its lifetime without draining recording/replay.
        // Map / Unmap read only immutable fields (the description, the
        // heap's persistent guest mapping) and the atomic map count (Learn:
        // callable from several threads at once): a program can map its upload
        // buffers hundreds of times a frame, and an exclusive Map would drain
        // every replay in flight.
        return slot == ResourceSlot::GetGPUVirtualAddress ||
                       slot == ResourceSlot::GetDesc ||
                       // Fixed at creation too. A streaming renderer asks
                       // for every resource it is about to fill.
                       slot == ResourceSlot::GetDesc1 ||
                       slot == ResourceSlot::GetHeapProperties ||
                       slot == ResourceSlot::GetProtectedResourceSession ||
                       slot == ResourceSlot::Map || slot == ResourceSlot::Unmap ||
                       // The same immutable fields and the texture's own
                       // memory, whose accesses the application orders.
                       slot == ResourceSlot::WriteToSubresource ||
                       slot == ResourceSlot::ReadFromSubresource
                   ? Mode::Shared : Mode::Exclusive;
    }
    if (table == table_for(Kind::Fence)) {
        // SetEventOnCompletion arms the event bridge (its own lock) on the
        // fence's timeline, read under m_remove_mutex as GetCompletedValue
        // reads it. A rendering thread calls it every frame; an exclusive hold
        // would wait for the replay in flight and stall every recording thread
        // behind its raised writer flag.
        // Signal sets the fence from the CPU and runs the queue work it
        // releases: replay state, so it runs under m_replay_mutex as a queue
        // Signal does, and exclusive while a Present or tile mapping is
        // queued (method()). A rendering thread can signal a fence every frame;
        // an exclusive hold would wait for the replay in flight, and its raised
        // writer flag would stall every recording thread meanwhile (measured:
        // ~3 ms a frame for one call).
        return slot == FenceSlot::GetCompletedValue ||
                       slot == FenceSlot::SetEventOnCompletion ||
                       slot == FenceSlot::Signal
                   ? Mode::Shared
                   : Mode::Exclusive;
    }
    if (table == table_for(Kind::Heap)) {
        // The description is fixed at creation.
        return slot == HeapSlot::GetDesc ? Mode::Shared : Mode::Exclusive;
    }
    if (table == table_for(Kind::CommandQueue)) {
        return slot == CommandQueueSlot::ExecuteCommandLists ||
                       slot == CommandQueueSlot::Signal ||
                       slot == CommandQueueSlot::Wait ||
                       slot == CommandQueueSlot::GetTimestampFrequency ||
                       // Two clock reads, no queue state.
                       slot == CommandQueueSlot::GetClockCalibration ||
                       // The description is fixed at creation.
                       slot == CommandQueueSlot::GetDesc
                   ? Mode::Shared
                   : Mode::Exclusive;
    }
    if (table == table_for(Kind::Device)) {
        switch (slot) {
        case DeviceSlot::GetDescriptorHandleIncrementSize:
        case DeviceSlot::GetDeviceRemovedReason:
        case DeviceSlot::CreateConstantBufferView:
        case DeviceSlot::CreateShaderResourceView:
        case DeviceSlot::CreateUnorderedAccessView:
        case DeviceSlot::CreateRenderTargetView:
        case DeviceSlot::CreateDepthStencilView:
        case DeviceSlot::CreateSampler:
        case DeviceSlot::CopyDescriptors:
        case DeviceSlot::CopyDescriptorsSimple:
        case DeviceSlot::CreateSamplerFeedbackUnorderedAccessView:
        case DeviceSlot::CreateSampler2:
        // Pure queries of the device's layout rules (Frontend::layout,
        // built once): no object, map or pool is read or changed, so they
        // need not wait for a replay or recording.
        case DeviceSlot::GetNodeCount:
        case DeviceSlot::GetCustomHeapProperties:
        case DeviceSlot::GetAdapterLuid:
        case DeviceSlot::GetResourceAllocationInfo:
        case DeviceSlot::GetResourceAllocationInfo1:
        case DeviceSlot::GetResourceAllocationInfo2:
        case DeviceSlot::GetResourceAllocationInfo3:
        case DeviceSlot::GetCopyableFootprints:
        case DeviceSlot::GetCopyableFootprints1:
        // These look their objects up and change none: all memory is
        // resident. EnqueueMakeResident also signals its fence, as
        // ID3D12Fence::Signal does (method() and device_entry() treat it so).
        // A streaming renderer makes them in every frame.
        case DeviceSlot::MakeResident:
        case DeviceSlot::Evict:
        case DeviceSlot::EnqueueMakeResident:
            return Mode::Shared;
        default:
            return Mode::Exclusive;
        }
    }
    if (table == table_for(Kind::SwapChain) &&
        slot == SwapChainSlot::GetFullscreenState) {
        // Reads the chain's exclusive-mode state under the DXGI lock
        // (swap_chain_needs_dxgi_lock). Every writer of that state holds
        // the exclusive lock (Present, SetFullscreenState, ResizeTarget)
        // or runs its transition with no frontend lock (run_unlocked), and
        // SetFullscreenState / ResizeTarget hold the DXGI lock too.
        return Mode::Shared;
    }
    if (table == table_for(Kind::SwapChain) &&
        slot == SwapChainSlot::GetLastPresentCount) {
        // Reads present_count under the chain's present_mutex, which the
        // shared host Present holds when it counts; an exclusive Present
        // excludes this. A rendering thread can ask every frame; an exclusive
        // hold would wait for the replay in flight (measured: ~2.4 ms a frame
        // for one call).
        return Mode::Shared;
    }
    if (table == table_for(Kind::SwapChain) &&
        slot == SwapChainSlot::GetCurrentBackBufferIndex &&
        switches::d3d12::d3d12_present_async.enabled()) {
        return Mode::Shared;
    }
    return Mode::Exclusive;
}

/// Adds the call's whole duration (the lock wait included) to its family.
struct ApiTimer {
    u64 start{0};
    const char* exclusive_name{nullptr};
    ::vitreo::graphics::frame_profile::Time family{::vitreo::graphics::frame_profile::Time::ApiOther};
    ~ApiTimer() {
        if (start == 0) return;
        ::vitreo::graphics::frame_profile::add(family, ::vitreo::graphics::frame_profile::now_ns() - start);
        if (exclusive_name != nullptr) {
            ::vitreo::graphics::frame_profile::note_exclusive_api(
                exclusive_name, ::vitreo::graphics::frame_profile::now_ns() - start);
        }
        ::vitreo::graphics::frame_profile::add(::vitreo::graphics::frame_profile::Counter::ApiCalls);
        if (family == ::vitreo::graphics::frame_profile::Time::ApiPresent) {
            ::vitreo::graphics::frame_profile::tick();
        }
    }
};

bool swap_chain_needs_dxgi_lock(usize table, usize slot) {
    if (table != table_for(Kind::SwapChain)) return false;
    using S = SwapChainSlot;
    switch (slot) {
    case S::GetParent:
    case S::SetFullscreenState:
    case S::GetFullscreenState:
    case S::ResizeTarget:
    case S::GetRestrictToOutput:
        return true;
    default:
        return false;
    }
}

}  // namespace

bool Frontend::shared_ref_count(Marshaler& m, usize table, usize slot) {
    // Learn (IUnknown::AddRef / Release): the count is per interface owner
    // and the calls are thread-safe. Counting changes no other object, map
    // or pool, so it waits for no replay or recording; only the release of
    // the last reference (which destroys) needs the exclusive lock.
    FrontendLock lock(*this, FrontendRwLock::Mode::Shared);
    const GuestAddr self = m.arg_ptr(0);
    if (m_tearoffs.contains(self)) return false;
    Object* const found = find_object(self);
    if (found == nullptr || table_for(found->kind) != table) return false;
    Object& object = *found;
    switch (object.kind) {
    case Kind::SwapChain:
    case Kind::SdkConfiguration:
    case Kind::DeviceFactory:
    case Kind::DredSettings:
        return false;
    default:
        break;
    }
    if (slot == 1) {
        m.set_return(object.ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
        return true;
    }
    // A resource whose final Release was deferred still holds its device:
    // the device's Release counts after the exclusive path reaps it.
    if (object.kind == Kind::Device &&
        m_has_deferred_releases.load(std::memory_order_acquire)) {
        return false;
    }
    u32 count = object.ref_count.load(std::memory_order_relaxed);
    while (count > 1) {
        if (object.ref_count.compare_exchange_weak(count, count - 1,
                                                   std::memory_order_acq_rel)) {
            m.set_return(count - 1);
            return true;
        }
    }
    // The final reference: a streaming renderer drops a placed resource about
    // every other frame; an exclusive hold would wait for the replay in flight
    // (measured: ~1.9 ms a frame for ~0.6 calls).
    if (count == 1 && try_defer_final_release(object)) {
        m.set_return(0);
        return true;
    }
    return false;
}

bool Frontend::shared_query_interface(Marshaler& m, usize table, usize slot) {
    // Learn (IUnknown::QueryInterface): callable from any thread. The answer
    // is a fixed property of the object's kind and the reference it adds is
    // an atomic count, so it waits for no replay. Renderers ask a command
    // list for its newer interfaces every frame; an exclusive hold would make
    // each call wait for the whole replay in flight.
    FrontendLock lock(*this, FrontendRwLock::Mode::Shared);
    const GuestAddr self = m.arg_ptr(0);
    if (m_tearoffs.contains(self)) return false;
    Object* const found = find_object(self);
    if (found == nullptr || table_for(found->kind) != table) return false;
    switch (found->kind) {
    case Kind::SwapChain:
    case Kind::SdkConfiguration:
    case Kind::DeviceFactory:
    case Kind::DredSettings:
        return false;
    default:
        break;
    }
    Object* object = found;
    if (slot == 7) {
        if (found->kind == Kind::Device) return false;
        object = find<Device>(found->device, Kind::Device);
    }
    const GuestAddr out = m.arg_ptr(2);
    Guid iid{};
    if (object == nullptr || out == 0 || !read_guid(m.arg_ptr(1), iid) ||
        iid == IID_ID3DDESTRUCTIONNOTIFIER ||
        tearoff_table(*object, iid) != INTERFACE_TABLE_COUNT) {
        return false;
    }
    const bool answered = answers(*object, iid);
    if (answered) object->ref_count.fetch_add(1, std::memory_order_relaxed);
    (void)write_pointer(out, answered ? object->address : 0);
    m.set_return(answered ? S_OK : E_NOINTERFACE);
    return true;
}

namespace {

std::atomic<u64> g_fast_entry_generation{1};

/// One thread's last command list or device (Frontend::command_list_entry,
/// Frontend::device_entry).
template <typename T>
struct FastEntryCache {
    const Frontend* frontend{nullptr};
    GuestAddr self{0};
    T* object{nullptr};
    u64 generation{0};
};
thread_local FastEntryCache<CommandList> t_command_list_entry;
thread_local FastEntryCache<Device> t_device_entry;

/// The live T whose own interface pointer is @p self, through @p cache; null
/// for anything else. The caller holds the frontend lock.
template <typename T>
[[nodiscard]] T* fast_entry_object(Frontend& f, FastEntryCache<T>& cache, GuestAddr self,
                                   Kind kind) {
    const u64 generation = fast_entry_generation();
    if (cache.frontend == &f && cache.self == self && cache.generation == generation) {
        return cache.object;
    }
    if (f.m_tearoffs.find(self) != f.m_tearoffs.end()) return nullptr;
    Object* const found = f.find_object(self);
    if (found == nullptr || found->kind != kind) return nullptr;
    cache = {&f, self, static_cast<T*>(found), generation};
    return cache.object;
}

}  // namespace

u64 fast_entry_generation() noexcept {
    return g_fast_entry_generation.load(std::memory_order_acquire);
}

CommandList::~CommandList() {
    g_fast_entry_generation.fetch_add(1, std::memory_order_acq_rel);
}

Device::~Device() {
    g_fast_entry_generation.fetch_add(1, std::memory_order_acq_rel);
}

void Frontend::command_list_entry(Marshaler& m, usize slot) {
    const usize table = table_for(Kind::CommandList);
    // A call made under a hold this thread already has (a guest callback
    // re-entering) keeps method()'s full path.
    if (slot < GraphicsCommandListSlot::Close || m_lock.depth() != 0) {
        method(m, table, slot);
        return;
    }
    {
        ApiTimer timer;
        if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
            timer.start = ::vitreo::graphics::frame_profile::now_ns();
        }
        // method()'s hold for these slots (lock_mode: Recording); nothing
        // else in its prelude applies to them (no drain, no DXGI lock, no
        // reap -- those are exclusive or other interfaces only).
        FrontendLock lock(*this, FrontendRwLock::Mode::Recording);
        CommandList* const list = fast_entry_object(*this, t_command_list_entry, m.arg_ptr(0),
                                                    Kind::CommandList);
        if (list != nullptr) {
            if (timer.start != 0) timer.family = api_family(Kind::CommandList, slot);
            command_list_method(m, *list, slot);
            return;
        }
        timer.start = 0;  // method() times its own call
    }
    method(m, table, slot);
}

void Frontend::device_entry(Marshaler& m, usize slot) {
    const usize table = table_for(Kind::Device);
    // Only slots method() would take under the Shared hold and then hand to
    // device_method; a nested call keeps its full path.
    if (m_lock.depth() == 0 && lock_mode(table, slot) == FrontendRwLock::Mode::Shared &&
        slot > 7 && slot != DeviceSlot::EnqueueMakeResident) {
        ApiTimer timer;
        if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
            timer.start = ::vitreo::graphics::frame_profile::now_ns();
        }
        FrontendLock lock(*this, FrontendRwLock::Mode::Shared);
        if (Device* const device = fast_entry_object(*this, t_device_entry, m.arg_ptr(0),
                                                     Kind::Device)) {
            if (timer.start != 0) timer.family = api_family(Kind::Device, slot);
            device_method(m, *device, slot);
            return;
        }
        timer.start = 0;  // method() times its own call
    }
    method(m, table, slot);
}

namespace {

/// A hold of the frontend lock taken only when it is there for the taking.
class BriefFrontendLock {
public:
    BriefFrontendLock(FrontendRwLock& lock, FrontendRwLock::Mode mode)
        : m_lock(lock), m_hold(lock.try_lock_shared(mode)) {}
    ~BriefFrontendLock() {
        if (m_hold) m_lock.unlock_shared(m_hold);
    }
    BriefFrontendLock(const BriefFrontendLock&) = delete;
    BriefFrontendLock& operator=(const BriefFrontendLock&) = delete;
    explicit operator bool() const noexcept { return static_cast<bool>(m_hold); }

private:
    FrontendRwLock& m_lock;
    FrontendRwLock::Brief m_hold;
};

}  // namespace

bool Frontend::brief_command_list_entry(Marshaler& m, usize slot) {
    ApiTimer timer;
    if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
        timer.start = ::vitreo::graphics::frame_profile::now_ns();
        timer.family = api_family(Kind::CommandList, slot);
    }
    const BriefFrontendLock lock(m_lock, FrontendRwLock::Mode::Recording);
    CommandList* const list =
        lock ? fast_entry_object(*this, t_command_list_entry, m.arg_ptr(0), Kind::CommandList)
             : nullptr;
    if (list == nullptr) {
        timer.start = 0;  // the entry that makes the call times it
        return false;
    }
    command_list_method(m, *list, slot);
    return true;
}

bool Frontend::brief_device_entry(Marshaler& m, usize slot) {
    ApiTimer timer;
    if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
        timer.start = ::vitreo::graphics::frame_profile::now_ns();
        timer.family = api_family(Kind::Device, slot);
    }
    const BriefFrontendLock lock(m_lock, FrontendRwLock::Mode::Shared);
    Device* const device =
        lock ? fast_entry_object(*this, t_device_entry, m.arg_ptr(0), Kind::Device) : nullptr;
    if (device == nullptr) {
        timer.start = 0;  // the entry that makes the call times it
        return false;
    }
    device_method(m, *device, slot);
    return true;
}

namespace {

/// The device's pipeline creations and the pipeline library's own methods.
[[nodiscard]] bool creates_pipelines(usize table, usize slot) {
    return (table == table_for(Kind::Device) &&
            (slot == DeviceSlot::CreateGraphicsPipelineState ||
             slot == DeviceSlot::CreateComputePipelineState ||
             slot == DeviceSlot::CreatePipelineState)) ||
           (table == table_for(Kind::PipelineLibrary) &&
            slot >= PipelineLibrarySlot::StorePipeline);
}

}  // namespace

bool Frontend::try_shared_pipeline_call(Marshaler& m, usize table, usize slot) {
    if (!m_vtables_ready || !async_submit() || m_stage_capturing) return false;
    const GuestAddr self = m.arg_ptr(0);
    if (m_tearoffs.contains(self)) return false;
    Object* const found = find_object(self);
    if (found == nullptr || table_for(found->kind) != table) return false;
    // A new object is handed out only through an interface of its own
    // (return_new_object): no tear-off is made, which would change the maps.
    if (found->kind == Kind::Device) {
        auto& device = static_cast<Device&>(*found);
        if (device.removed_reason != S_OK) return false;
        device_method(m, device, slot);
    } else {
        pipeline_library_method(m, static_cast<PipelineLibrary&>(*found), slot);
    }
    return true;
}

void Frontend::method(Marshaler& m, usize table, usize slot) {
    ApiTimer timer;
    if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
        timer.start = ::vitreo::graphics::frame_profile::now_ns();
    }
    if ((slot == 1 || slot == 2) && table < INTERFACE_TABLE_COUNT &&
        shared_ref_count(m, table, slot)) {
        return;
    }
    if ((slot == 0 || slot == 7) && table < INTERFACE_TABLE_COUNT &&
        m_lock.depth() == 0 && shared_query_interface(m, table, slot)) {
        return;
    }
    if (table == table_for(Kind::Device) && m_lock.depth() == 0 &&
        (slot == DeviceSlot::CreatePlacedResource || slot == DeviceSlot::CreatePlacedResource1 ||
         slot == DeviceSlot::CreatePlacedResource2) &&
        switches::d3d12::d3d12_shared_placed_textures.enabled()) {
        FrontendLock shared(*this, FrontendRwLock::Mode::Shared);
        auto* device = find<Device>(m.arg_ptr(0), Kind::Device);
        const int variant = slot == DeviceSlot::CreatePlacedResource ? 0 :
                            slot == DeviceSlot::CreatePlacedResource1 ? 1 : 2;
        if (device != nullptr && try_create_placed_resource(m, *device, variant)) {
            timer.family = ::vitreo::graphics::frame_profile::Time::ApiResource;
            return;
        }
    }
    // Creating a heap or a committed resource changes no object a replay or a
    // recording holds (Learn: ID3D12Device is free-threaded). A streaming
    // renderer does it while it draws; an exclusive hold would make each call
    // wait for the replay and every list translation in flight, and would hold
    // up all of them (measured: 2.6 ms a frame of the caller, more of its
    // workers).
    if (table == table_for(Kind::Device) && m_lock.depth() == 0) {
        const bool heap = slot == DeviceSlot::CreateHeap || slot == DeviceSlot::CreateHeap1;
        const int committed = slot == DeviceSlot::CreateCommittedResource    ? 0
                              : slot == DeviceSlot::CreateCommittedResource1 ? 1
                              : slot == DeviceSlot::CreateCommittedResource2 ? 2
                              : slot == DeviceSlot::CreateCommittedResource3 ? 3
                                                                             : -1;
        if (heap || committed >= 0) {
            FrontendLock shared(*this, FrontendRwLock::Mode::Shared);
            auto* device = find<Device>(m.arg_ptr(0), Kind::Device);
            if (device != nullptr &&
                (heap ? try_create_heap(m, *device, slot == DeviceSlot::CreateHeap ? 0 : 1)
                      : try_create_committed_resource(m, *device, committed))) {
                timer.family = ::vitreo::graphics::frame_profile::Time::ApiResource;
                return;
            }
        }
    }
    if (m_lock.depth() == 0 && creates_pipelines(table, slot)) {
        // Creating a pipeline changes no object a replay or a recording holds
        // either (it is free-threaded too), and a program that loads does it on
        // every core: an exclusive hold would make those threads wait for each
        // other.
        FrontendLock shared(*this, FrontendRwLock::Mode::Shared);
        if (try_shared_pipeline_call(m, table, slot)) {
            if (table == table_for(Kind::Device)) timer.family = api_family(Kind::Device, slot);
            return;
        }
    }
    const bool swap_chain = table == table_for(Kind::SwapChain);
    const bool async_present = swap_chain && switches::d3d12::d3d12_present_async.enabled();
    // The user's frame rate limit. A test shows nothing, and a caller that
    // asked not to wait does not.
    constexpr u32 kDxgiPresentTest = 0x1;
    constexpr u32 kDxgiPresentDoNotWait = 0x8;
    if (swap_chain && m_lock.depth() == 0 &&
        (slot == SwapChainSlot::Present || slot == SwapChainSlot::Present1) &&
        (m.arg32(2) & (kDxgiPresentTest | kDxgiPresentDoNotWait)) == 0) {
        hold_frame_to_limit(m.arg_ptr(0));
    }
    if (async_present && slot == SwapChainSlot::Present && m_lock.depth() == 0 &&
        async_submit()) {
        const auto accept = [&](std::shared_ptr<PresentBacklog>& full) {
            FrontendLock shared(*this, FrontendRwLock::Mode::Shared);
            return try_async_present(m.arg_ptr(0), m.arg32(1), m.arg32(2), full);
        };
        std::shared_ptr<PresentBacklog> full;
        bool accepted = accept(full);
        // The queue is held behind a fence wait past this limit: present()
        // answers, which queues behind that wait without blocking.
        while (!accepted && full) {
            {
                const ::vitreo::graphics::frame_profile::Scope waiting(
                    ::vitreo::graphics::frame_profile::Time::PresentWait);
                if (!full->wait_for_place(std::chrono::milliseconds(1000))) break;
            }
            full.reset();
            accepted = accept(full);
        }
        if (accepted) {
            timer.family = ::vitreo::graphics::frame_profile::Time::ApiPresent;
            if (timer.start != 0) {
                ::vitreo::graphics::frame_profile::note_internal("d3d12-present-host-async");
            }
            m.set_return(S_OK);
            return;
        }
    }
    // GetBuffer reads the chain's buffer list, which only the exclusive
    // calls (ResizeBuffers, creation, the final Release) change, and AddRefs
    // the buffer, an atomic count (shared_ref_count). A rendering thread asks
    // for the back buffer every frame; an exclusive hold would make each call
    // wait for the replay in flight (measured: 6.5 ms a frame for 2 calls).
    if (swap_chain && slot == SwapChainSlot::GetBuffer && m_lock.depth() == 0) {
        FrontendLock shared(*this, FrontendRwLock::Mode::Shared);
        if (try_shared_get_buffer(m)) return;
    }
    // Queue Signal / Wait run queued work, shared unless a Present or a tile
    // mapping is queued (those own exclusive state; m_exclusive_queue_ops
    // only rises under the exclusive lock, so a recheck under the shared
    // hold is final).
    // A CPU fence Signal pumps the queues the same way.
    const bool queue_sync = (table == table_for(Kind::CommandQueue) &&
                             (slot == CommandQueueSlot::Signal ||
                              slot == CommandQueueSlot::Wait)) ||
                            (table == table_for(Kind::Fence) && slot == FenceSlot::Signal) ||
                            (table == table_for(Kind::Device) &&
                             slot == DeviceSlot::EnqueueMakeResident);
    FrontendRwLock::Mode mode = lock_mode(table, slot);
    if (queue_sync && m_exclusive_queue_ops.load() != 0) {
        mode = FrontendRwLock::Mode::Exclusive;
    }
    if (timer.start != 0 && mode == FrontendRwLock::Mode::Exclusive &&
        table < INTERFACE_TABLE_COUNT && slot < INTERFACE_TABLES[table].method_count) {
        timer.exclusive_name = INTERFACE_TABLES[table].method_names[slot];
    }
    // An exclusive call that orders work on a queue sees every submission
    // made before it replayed (the submission thread, d3d12_queue.cpp):
    // the queue's own exclusive slots (tile mappings, a Signal / Wait made
    // exclusive by queued exclusive work) and the swap chain calls that
    // queue behind or replace the presented frames (Present, Present1,
    // ResizeBuffers, ResizeBuffers1, SetFullscreenState, ResizeTarget).
    // Its queries (GetFullscreenState, GetDesc, GetBuffer, ...) read
    // swap-chain state those calls set at call time. The wait is made with
    // no lock held: the submission thread takes the shared one. The queue's
    // clock and description are not replay state.
    //
    // No other call waits. Creation, queries, private data and Release
    // change nothing a queued submission reads: the exclusive lock already
    // excludes the replay while they run, and Learn requires an object a
    // submitted list references to stay alive and unchanged until that
    // work completes, which a fence reports only after the replay (a queue
    // Signal runs on the submission thread after it). Waiting here would make
    // resource creation wait out the whole submission backlog.
    const bool swap_chain_orders = swap_chain &&
        (slot == SwapChainSlot::Present || slot == SwapChainSlot::Present1 ||
         slot == SwapChainSlot::ResizeBuffers || slot == SwapChainSlot::ResizeBuffers1 ||
         slot == SwapChainSlot::SetFullscreenState || slot == SwapChainSlot::ResizeTarget);
    // A host-queued frame must be handed to the presenter in the state at
    // acceptance, before the application changes that state or drops its
    // final reference. The shared AddRef/non-final Release path is above.
    const bool changes_presenter = async_present && m_host_presents.load() != 0 &&
        (slot == SwapChainSlot::Release || slot == SwapChainSlot::SetSourceSize ||
         slot == SwapChainSlot::SetBackgroundColor || slot == SwapChainSlot::SetRotation ||
         slot == SwapChainSlot::SetColorSpace1 || slot == SwapChainSlot::SetHDRMetaData);
    if (mode == FrontendRwLock::Mode::Exclusive && m_lock.depth() == 0 &&
        (swap_chain_orders || changes_presenter ||
         (table == table_for(Kind::CommandQueue) &&
          slot != CommandQueueSlot::GetClockCalibration &&
          slot != CommandQueueSlot::GetDesc))) {
        const bool present = table == table_for(Kind::SwapChain) &&
            (slot == SwapChainSlot::Present || slot == SwapChainSlot::Present1);
        if (present && switches::d3d12::d3d12_present_prefix.enabled()) {
            drain_submission_prefix();
        } else {
            drain_submissions();
        }
    }
    std::optional<DxgiManager::ApiLock> dxgi_lock;
    if (swap_chain_needs_dxgi_lock(table, slot) && m_presentation.dxgi != nullptr) {
        dxgi_lock.emplace(*m_presentation.dxgi);
    }
    std::optional<FrontendLock> lock;
    lock.emplace(*this, mode);
    if (queue_sync && mode == FrontendRwLock::Mode::Shared &&
        m_exclusive_queue_ops.load() != 0) {
        lock.reset();
        lock.emplace(*this, FrontendRwLock::Mode::Exclusive);
    }
    // Destroy the resources whose final Release was taken shared, before
    // this call looks anything up (outermost exclusive hold only: an inner
    // or re-taken hold's caller may still use objects it found).
    if (m_lock.mode() == FrontendRwLock::Mode::Exclusive && m_lock.depth() == 1) {
        reap_deferred_releases();
    }
    const GuestAddr self = m.arg_ptr(0);
    if (const auto tearoff = m_tearoffs.find(self);
        tearoff != m_tearoffs.end()) {
        if (const auto owner = m_objects.find(tearoff->second);
            owner != m_objects.end()) {
            Object& object = *owner->second;
            if (table == table_index("DestructionNotifier") &&
                object.notifier == self) {
                notifier_method(m, object, slot);
                return;
            }
            for (const auto& [owned, pointer] : object.tearoff_pointers) {
                if (owned == table && pointer == self) {
                    tearoff_method(m, object, table, slot);
                    return;
                }
            }
        }
    }
    Object* const found = find_object(self);
    if (found == nullptr ||
        table_for(found->kind) != table ||
        table >= INTERFACE_TABLE_COUNT) {
        // A call through a dead or foreign interface. COM leaves it
        // undefined; answer the counting slots with 0 and the rest with the
        // generic failure, never touching an output.
        d3d12_diag("%s slot %zu on 0x%llx: not a live object of that "
                   "interface",
                   table < INTERFACE_TABLE_COUNT
                       ? INTERFACE_TABLES[table].export_name
                       : "?",
                   slot, static_cast<unsigned long long>(self));
        m.set_return(slot == 1 || slot == 2 ? 0u : E_INVALIDARG);
        return;
    }
    Object& object = *found;
    if (timer.start != 0) timer.family = api_family(object.kind, slot);
    // IDXGISwapChain is an IDXGIObject, not an ID3D12Object: its slots 3-7
    // are DXGI's (SetPrivateData .. GetDevice).
    if (object.kind == Kind::SwapChain) {
        swap_chain_method(m, static_cast<SwapChain&>(object), slot);
        return;
    }
    // The configuration objects are IUnknown-derived: no ID3D12Object slots.
    switch (object.kind) {
    case Kind::SdkConfiguration:
        if (slot <= 2 && common_method(m, slot, object)) return;
        sdk_configuration_method(m, static_cast<SdkConfiguration&>(object),
                                 slot);
        return;
    case Kind::DeviceFactory:
        if (slot <= 2 && common_method(m, slot, object)) return;
        device_factory_method(m, static_cast<DeviceFactory&>(object), slot);
        return;
    case Kind::DredSettings:
        if (slot <= 2 && common_method(m, slot, object)) return;
        dred_settings_method(m, static_cast<DredSettings&>(object), slot);
        return;
    default:
        break;
    }
    if (common_method(m, slot, object)) return;
    switch (object.kind) {
    case Kind::SwapChain:
    case Kind::SdkConfiguration:
    case Kind::DeviceFactory:
    case Kind::DredSettings:
        return;
    case Kind::Device:
        device_method(m, static_cast<Device&>(object), slot);
        return;
    case Kind::CommandQueue:
        command_queue_method(m, static_cast<CommandQueue&>(object), slot);
        return;
    case Kind::CommandAllocator:
        command_allocator_method(m, static_cast<CommandAllocator&>(object),
                                 slot);
        return;
    case Kind::Fence:
        fence_method(m, static_cast<Fence&>(object), slot);
        return;
    case Kind::CommandList:
        command_list_method(m, static_cast<CommandList&>(object), slot);
        return;
    case Kind::Heap:
        heap_method(m, static_cast<Heap&>(object), slot);
        return;
    case Kind::Resource:
        resource_method(m, static_cast<Resource&>(object), slot);
        return;
    case Kind::DescriptorHeap:
        descriptor_heap_method(m, static_cast<DescriptorHeap&>(object), slot);
        return;
    case Kind::RootSignature:
        root_signature_method(m, static_cast<RootSignature&>(object), slot);
        return;
    case Kind::PipelineState:
        pipeline_state_method(m, static_cast<PipelineState&>(object), slot);
        return;
    case Kind::QueryHeap:
    case Kind::CommandSignature:
        simple_child_method(m, object, slot);
        return;
    case Kind::PipelineLibrary:
        pipeline_library_method(m, static_cast<PipelineLibrary&>(object), slot);
        return;
    case Kind::ShaderCacheSession:
        shader_cache_session_method(m, static_cast<ShaderCacheSession&>(object),
                                    slot);
        return;
    case Kind::StateObject:
        // ID3D12StateObject adds nothing to ID3D12Pageable.
        simple_child_method(m, object, slot);
        return;
    case Kind::LifetimeTracker:
        lifetime_tracker_method(m, static_cast<LifetimeTracker&>(object), slot);
        return;
    }
}

void Frontend::simple_child_method(Marshaler& m, Object& object, usize slot) {
    // ID3D12QueryHeap and ID3D12CommandSignature add nothing to
    // ID3D12Pageable: every slot is handled by common_method.
    d3d12_diag("slot %zu on kind %u has no handler", slot,
               static_cast<unsigned>(object.kind));
    m.set_return(E_NOTIMPL);
}

}  // namespace vitreo::winapi::d3d12
