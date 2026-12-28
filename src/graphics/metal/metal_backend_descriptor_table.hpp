// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file metal_backend_descriptor_table.hpp
/// @brief Tier-2 argument-buffer descriptor tables
///
/// Private to vitreo_graphics_metal, split out of metal_device.mm: included
/// only by that target's .mm files, after <Metal/Metal.h> (the layering
/// check keeps Apple framework imports out of headers).

#include <vitreo/common.hpp>
#include "graphics/common/frame_profile.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_argument_slab_pool.hpp"
#include "graphics/metal/metal_backend_buffer.hpp"
#include "graphics/metal/metal_backend_state.hpp"
#include "graphics/metal/metal_backend_texture_2d.hpp"
#include "graphics/metal/metal_backend_texture_3d.hpp"
#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/metal_raytracing.hpp"
#include "graphics/metal/metal_residency.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <sys/mman.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vitreo::graphics {

inline void retain_cs_handle(void* object) {
    if (object != nullptr) {
        // Every draw handle is an id<MTL*>. The ARC bridge retains through
        // objc_retain directly; CFRetain first runs its toll-free-bridging
        // test (CF_IS_OBJC), ~1.4% of the D3D11 render thread at ~15 retains a
        // draw. MetalSubmitQueue::release_draw is the matching release.
        (void)CFBridgingRetain((__bridge id)object);
    }
}

/// Gives back a reference retain_cs_handle took, as directly.
inline void release_cs_handle(void* object) {
    if (object != nullptr) (void)CFBridgingRelease(object);
}

/// One descriptor table as a relocated draw captured it
/// (MetalBackendDescriptorTable::publish_relocated): the table's words and
/// the resources they reach, except its buffer and typed-buffer slots. Those
/// are relocations (`sources`): D3D11 renames a buffer's storage, so their
/// words and residency are resolved when the draw is spliced into the
/// stream, and the words published into an argument buffer of their own
/// then (metal_submit_queue_command_list.mm). Immutable once published;
/// consecutive draws over an unchanged table share one.
// Native descriptor words/residency do not change when only buffer relocation
// sources change. Own those immutable bytes and native handles once.
struct MetalRelocatedTableContents {
    std::vector<u64> words;
    std::vector<void*> resident;
    ~MetalRelocatedTableContents() {
        for (void* handle : resident) if (handle != nullptr) CFRelease(handle);
    }
};

struct MetalRelocatedTable {
    struct Source {
        u32 slot{0};
        /// A buffer bound at @c offset, or a typed-buffer view: held by the
        /// frontend's recording for the list's life.
        const MetalBackendBuffer* buffer{nullptr};
        MetalBackendTextureBuffer* typed{nullptr};
        u64 offset{0};
    };
    MetalRelocatedTable() = default;
    MetalRelocatedTable(const MetalRelocatedTable&) = delete;
    MetalRelocatedTable& operator=(const MetalRelocatedTable&) = delete;
    void* device{nullptr};
    std::shared_ptr<const MetalRelocatedTableContents> contents;
    [[nodiscard]] const std::vector<u64>& words() const { return contents->words; }
    [[nodiscard]] const std::vector<void*>& resident() const { return contents->resident; }
    std::vector<Source> sources;
};

/// What a draw needs of a table whichever of the two kinds it is.
class MetalDescriptorTable : public BackendDescriptorTable {
public:
    /// BackendDescriptorTableDesc::held_by_frontend, in effect: the table is a
    /// MetalHeldDescriptorTable. Otherwise a MetalBackendDescriptorTable.
    [[nodiscard]] bool held() const noexcept { return m_is_held; }
    /// BackendDescriptorTableDesc::shader_writes.
    [[nodiscard]] bool shader_writes() const noexcept { return m_desc_shader_writes; }

protected:
    MetalDescriptorTable(const BackendDescriptorTableDesc& desc, bool held) noexcept
        : m_is_held(held), m_desc_shader_writes(desc.shader_writes) {}

private:
    const bool m_is_held;
    const bool m_desc_shader_writes;
};

/// A held table names @p desc's texture to draws: it may be a render target,
/// whose passes are ordered by who samples it, or its memory is its own, which
/// Metal tracks and only a declaration makes resident.
[[nodiscard]] inline bool texture_orders_passes(const BackendTexture2DDesc& desc) noexcept {
    return desc.render_target || desc.depth_stencil || desc.heap == nullptr;
}

/// A Tier-2 argument buffer the frontend writes in place
/// (BackendDescriptorTableDesc::held_by_frontend): the words the GPU reads,
/// pinned for the table's life, and the textures named to draws, retained. The
/// frontend's API orders writes against every reader, so no lock, and no
/// record of what a slot last held. An engine keeps many thousands of these and
/// goes through them every frame, so what a draw asks of one is in it, on one
/// cache line.
class alignas(128) MetalHeldDescriptorTable final : public MetalDescriptorTable {
public:
    MetalHeldDescriptorTable(void* device, const BackendDescriptorTableDesc& desc)
        : MetalDescriptorTable(desc, true), m_device(device), m_slots(desc.slot_count) {
        m_slice = MetalArgumentSlabPool::instance().acquire(
            device, usize{desc.slot_count} * sizeof(u64), 0,
            MetalSubmitQueue::instance().completed_generation());
        if (!m_slice) return;
        m_buffer = m_slice.buffer();
        m_words = reinterpret_cast<u64*>(m_slice.data());
        std::memset(m_words, 0, usize{desc.slot_count} * sizeof(u64));
    }
    ~MetalHeldDescriptorTable() override {
        if (!m_slice) return;
        // Work recorded until now may still read the words; the slab is
        // not reused before it completes.
        m_slice.slab->retag(MetalSubmitQueue::instance().recording_generation());
        for (const auto& named : m_textures) release_cs_handle(named.handle);
    }

    [[nodiscard]] bool valid() const noexcept override { return m_device != nullptr && m_words != nullptr; }
    [[nodiscard]] unsigned slot_count() const noexcept override { return m_slots; }
    [[nodiscard]] u64* words() noexcept override { return m_words; }
    [[nodiscard]] u64 words_address() const noexcept override {
        return ((__bridge id<MTLBuffer>)m_buffer).gpuAddress + m_slice.offset;
    }
    /// The table for one draw or dispatch: its words' buffer and offset, and
    /// the textures it names that order passes, appended to @p resident.
    /// Nothing is retained.
    [[nodiscard]] void* buffer(std::vector<void*>& resident, usize& offset) const {
        for (const auto& named : m_textures) resident.push_back(named.handle);
        offset = m_slice.offset;
        return m_buffer;
    }

    [[nodiscard]] bool set_texture(unsigned slot, const BackendTexture2D* texture,
                                   const BackendTextureViewDesc& view) override {
        if (slot >= m_slots) return false;
        if (texture == nullptr) {
            clear_slot(slot);
            return true;
        }
        const auto* metal = static_cast<const MetalBackendTexture2D*>(texture);
        if (!metal->valid()) return false;
        void* handle = metal->native_shader_handle(view, view.mip_levels != 1);
        return handle != nullptr && hold_texture(slot, 0, handle, texture_orders_passes(metal->desc()));
    }
    [[nodiscard]] bool set_prepared_texture(unsigned slot, const BackendTexture2D* texture,
                                            BackendPreparedTextureView prepared) override {
        if (slot >= m_slots || texture == nullptr || !prepared) return false;
        return hold_texture(slot, prepared.gpu_resource_id, const_cast<void*>(prepared.texture),
                            texture_orders_passes(texture->desc()));
    }
    [[nodiscard]] bool set_texture_3d(unsigned slot, const BackendTexture3D* texture) override {
        if (slot >= m_slots) return false;
        if (texture == nullptr) {
            clear_slot(slot);
            return true;
        }
        const auto* metal = static_cast<const MetalBackendTexture3D*>(texture);
        if (!metal->valid()) return false;
        void* handle = metal->native_handle();
        const auto& desc = metal->desc();
        return handle != nullptr && hold_texture(slot, 0, handle, desc.render_target || desc.heap == nullptr);
    }
    [[nodiscard]] bool set_buffer(unsigned slot, const BackendBuffer* buffer, u64 offset,
                                  u64* installed_address = nullptr) override {
        if (slot >= m_slots) return false;
        if (buffer == nullptr) {
            if (installed_address != nullptr) return false;
            clear_slot(slot);
            return true;
        }
        const auto* metal = static_cast<const MetalBackendBuffer*>(buffer);
        const u64 base = metal->valid() ? metal->device_address() : 0;
        if (base == 0 || offset > ~u64{0} - base) return false;
        hold_word(slot, base + offset);
        if (installed_address != nullptr) *installed_address = base + offset;
        return true;
    }
    [[nodiscard]] bool set_texture_buffer(unsigned slot, const BackendTextureBuffer* view) override {
        if (slot >= m_slots) return false;
        if (view == nullptr) {
            clear_slot(slot);
            return true;
        }
        if (!view->valid()) return false;
        void* handle = const_cast<MetalBackendTextureBuffer*>(static_cast<const MetalBackendTextureBuffer*>(view))
                           ->native_shader_handle();
        return handle != nullptr && hold_texture(slot, 0, handle, false);
    }
    [[nodiscard]] bool set_sampler(unsigned slot, const BackendSamplerDesc& sampler) override {
        if (slot >= m_slots) return false;
        // The cache keeps its states for the process's life.
        void* state = MetalPassStateCache(m_device).sampler_state(sampler);
        if (state == nullptr) return false;
        @autoreleasepool { hold_word(slot, ((__bridge id<MTLSamplerState>)state).gpuResourceID._impl); }
        return true;
    }
    [[nodiscard]] bool slot_contents(unsigned slot, u64& word, const void*& owned,
                                     const void*& storage) const noexcept override {
        if (slot >= m_slots) return false;
        word = m_words[slot];
        owned = storage = nullptr;
        for (const auto& named : m_textures) {
            if (named.slot == slot) owned = named.handle;
        }
        return true;
    }
    void clear_slot(unsigned slot) override {
        if (slot < m_slots) hold_word(slot, 0);
    }
    void recycle(unsigned slots) override {
        slots = std::min(slots, m_slots);
        std::memset(m_words, 0, usize{slots} * sizeof(u64));
        std::erase_if(m_textures, [slots](const NamedTexture& named) {
            if (named.slot >= slots) return false;
            release_cs_handle(named.handle);
            return true;
        });
    }

private:
    struct NamedTexture {
        unsigned slot;
        void* handle;
    };
    void hold_word(unsigned slot, u64 word) {
        if (!m_textures.empty()) [[unlikely]] {
            std::erase_if(m_textures, [slot](const NamedTexture& named) {
                if (named.slot != slot) return false;
                release_cs_handle(named.handle);
                return true;
            });
        }
        m_words[slot] = word;
    }
    [[nodiscard]] bool hold_texture(unsigned slot, u64 word, void* handle, bool named) {
        if (word == 0) {
            @autoreleasepool { word = ((__bridge id<MTLTexture>)handle).gpuResourceID._impl; }
        }
        if (named) retain_cs_handle(handle);
        hold_word(slot, word);
        if (named) m_textures.push_back({slot, handle});
        return true;
    }

    void* m_device{nullptr};
    MetalArgumentSlice m_slice;
    void* m_buffer{nullptr};  ///< m_slice's.
    u64* m_words{nullptr};
    std::vector<NamedTexture> m_textures;
    unsigned m_slots{0};
};
static_assert(sizeof(MetalHeldDescriptorTable) == 128, "one is held per Vulkan descriptor set");

/// Memory that starts as zeros and is not written to become so: a descriptor
/// heap's window has a million slots, most of them never used, and what is kept
/// beside a slot takes no memory until the slot does. Reading a page gives it
/// memory just as writing does. Large blocks are pages of their own: calloc may
/// answer with a larger block freed before, which it has to clear.
template <typename T>
struct ZeroedAllocator {
    using value_type = T;
    ZeroedAllocator() = default;
    template <typename U>
    ZeroedAllocator(const ZeroedAllocator<U>&) noexcept {}
    [[nodiscard]] T* allocate(usize count) {
        const usize bytes = count * sizeof(T);
        void* memory = nullptr;
        if (bytes < kOwnPages) {
            memory = std::calloc(count, sizeof(T));
        } else {
            memory = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (memory == MAP_FAILED) memory = nullptr;
        }
        if (memory == nullptr) std::abort();
        return static_cast<T*>(memory);
    }
    void deallocate(T* memory, usize count) noexcept {
        const usize bytes = count * sizeof(T);
        if (bytes < kOwnPages) {
            std::free(memory);
        } else {
            ::munmap(memory, bytes);
        }
    }
    static constexpr usize kOwnPages = usize{1} << 20;
    /// A new element is the zeros already there.
    template <typename U>
    void construct(U*) noexcept {
        static_assert(std::is_trivially_copyable_v<U>);
    }
    template <typename U, typename... Args>
    void construct(U* at, Args&&... args) {
        ::new (static_cast<void*>(at)) U(std::forward<Args>(args)...);
    }
    template <typename U>
    bool operator==(const ZeroedAllocator<U>&) const noexcept { return true; }
};
/// Sized once, with resize(), from empty.
template <typename T>
using ZeroedSlots = std::vector<T, ZeroedAllocator<T>>;

/// A Tier-2 argument buffer holding one descriptor set.
///
/// Slot N is descriptor N, at byte `N * MSL_DESCRIPTOR_SLOT_BYTES`. Metal 3
/// descriptors are all 8 bytes -- `MTLResourceID` for a texture or sampler, a
/// `MTLGPUAddress` for a buffer -- so the class of a slot does not move the next
/// one, and one flat word array serves all three.
///
/// Writes land in a CPU-side shadow, never in GPU memory a draw might be reading.
/// `publish()` snapshots the shadow into a buffer the command stream owns, so a
/// binding changed after a draw was recorded cannot reach back into it. A clean
/// table republishes nothing, which is the common case: D3D binding state is
/// mostly stable across draws.
class MetalBackendDescriptorTable final : public MetalDescriptorTable {
public:
    MetalBackendDescriptorTable(void* device,
                                const BackendDescriptorTableDesc& desc)
        : MetalDescriptorTable(desc, false), m_device(device) {
        if (desc.slot_count == 0) return;
        if (desc.persistent) {
            // The argument buffer draws bind, written in place. Shared
            // storage: a CPU write is visible to the next command buffer.
            @autoreleasepool {
                id<MTLBuffer> buffer = [(__bridge id<MTLDevice>)device
                    newBufferWithLength:static_cast<NSUInteger>(desc.slot_count) *
                                        sizeof(u64)
                                options:MTLResourceStorageModeShared];
                if (buffer == nil) return;
                std::memset([buffer contents], 0, [buffer length]);
                m_live_words = static_cast<u64*>([buffer contents]);
                m_live = (__bridge_retained void*)buffer;
            }
            // Explicit ordering: what the slots name is made resident by
            // the backend's residency set (write_slot), not declared per
            // encoder from a log.
            if (!desc.explicit_ordering || !MetalResidency::instance().available()) {
                m_log = std::make_shared<MetalResidentLog>();
            } else {
                m_explicit = true;
                m_fast_window_buffer_word =
                    switches::graphics_metal::metal_fast_window_buffer_word.enabled();
                m_fast_typed_window_buffer_word =
                    switches::graphics_metal::metal_fast_typed_window_buffer_word.enabled();
            }
        }
        m_words.assign(desc.slot_count, 0ull);
        m_resources.resize(desc.slot_count);
        m_storage.resize(desc.slot_count);
        m_buffer_cached.resize(desc.slot_count);
        m_buffer_cache.resize(desc.slot_count);
        if (!desc.persistent) {
            // Draws take neither write ranges nor relocations from live words.
            m_slot_write.resize(desc.slot_count);
            m_relocated.resize(desc.slot_count);
        }
        m_reach.store(desc.slot_count, std::memory_order_relaxed);
    }

    ~MetalBackendDescriptorTable() override {
        if (m_update_owner.load(std::memory_order_relaxed) == this_thread_token()) {
            m_mutex.unlock();
        }
        if (m_live != nullptr) CFRelease(m_live);
        for (void* slot : m_resources) {
            if (slot == nullptr) continue;
            if (m_explicit) MetalResidency::instance().change(slot, nullptr);
            CFRelease(slot);
        }
        for (void* storage : m_storage) {
            if (storage == nullptr) continue;
            if (m_explicit) MetalResidency::instance().change(storage, nullptr);
            CFRelease(storage);
        }
    }

    [[nodiscard]] bool valid() const noexcept override {
        return m_device != nullptr && !m_words.empty();
    }

    void begin_update() override {
        m_mutex.lock();
        m_update_owner.store(this_thread_token(), std::memory_order_relaxed);
    }
    void end_update() override {
        if (m_update_owner.load(std::memory_order_relaxed) != this_thread_token()) return;
        m_update_owner.store(0, std::memory_order_relaxed);
        m_mutex.unlock();
    }
    [[nodiscard]] unsigned slot_count() const noexcept override {
        return static_cast<unsigned>(m_words.size());
    }

    [[nodiscard]] bool set_texture(unsigned slot,
                                   const BackendTexture2D* texture,
                                   const BackendTextureViewDesc& view) override {
        if (slot >= slot_count()) return false;
        if (texture == nullptr) {
            clear_slot(slot);
            return true;
        }
        const auto* metal = static_cast<const MetalBackendTexture2D*>(texture);
        if (!metal->valid()) return false;
        // Resolve the mip/slice/format window through the same helper the flat
        // path uses, so a table-bound SRV sees exactly what a flat-bound one
        // would. A view is a distinct MTLTexture with its own resource id.
        void* handle = metal->native_shader_handle(view, view.mip_levels != 1);
        if (handle == nullptr) return false;
        return write_texture_slot(slot, handle);
    }

    [[nodiscard]] bool set_prepared_texture(unsigned slot,
                                            const BackendTexture2D* texture,
                                            BackendPreparedTextureView prepared) override {
        if (slot >= slot_count() || texture == nullptr || !prepared) return false;
        void* handle = const_cast<void*>(prepared.texture);
        if (prepared.gpu_resource_id != 0) {
            return write_slot(slot, prepared.gpu_resource_id, handle);
        }
        return write_texture_slot(slot, handle);
    }

    [[nodiscard]] bool set_prepared_textures(
        unsigned first_slot, std::span<const BackendPreparedTextureView> views) override {
        if (views.empty()) return true;
        if (first_slot >= m_words.size() || views.size() > m_words.size() - first_slot) return false;
        for (const auto& view : views) {
            if (!view) return false;
        }
        const SlotLock lock(*this);
        auto* changes = m_explicit ? &m_prepared_residency_changes : nullptr;
        @autoreleasepool {
            unsigned slot = first_slot;
            const auto write_views = [&]<bool CleanUp>() {
                for (const auto& view : views) {
                    void* handle = const_cast<void*>(view.texture);
                    u64 gpu_resource_id = view.gpu_resource_id;
                    if (gpu_resource_id == 0) {
                        id<MTLTexture> texture = (__bridge id<MTLTexture>)handle;
                        gpu_resource_id = texture.gpuResourceID._impl;
                    }
                    if constexpr (CleanUp) {
                        write_slot_locked(slot, gpu_resource_id, handle, nullptr, false, changes);
                    } else {
                        write_slot_payload_locked(slot, gpu_resource_id, handle, nullptr, changes);
                    }
                    ++slot;
                }
            };
            // The table lock keeps these counts stable. Prepared SRVs
            // cannot add an acceleration structure or a relocated slot.
            if (m_acceleration_structures == 0 && m_relocated_slots == 0 &&
                switches::graphics_metal::metal_optimize_prepared_publication.enabled()) {
                write_views.operator()<false>();
                namespace fp = frame_profile;
                if (fp::WindowResolveScope::active()) [[unlikely]] {
                    fp::add(fp::Counter::WindowPreparedFastPublishSlots, views.size());
                }
            } else {
                write_views.operator()<true>();
            }
            if (changes != nullptr) {
                MetalResidency::instance().change_many(*changes);
                // New allocations are resident before their words become
                // visible in the persistent argument buffer.
                for (unsigned live_slot = first_slot; live_slot < slot; ++live_slot) {
                    if (m_live_words[live_slot] != m_words[live_slot]) {
                        m_live_words[live_slot] = m_words[live_slot];
                    }
                }
                for (const auto& change : *changes) {
                    if (change.before != nullptr) CFRelease(change.before);
                }
                changes->clear();
            }
        }
        return true;
    }

    [[nodiscard]] bool set_residency_texture(
        unsigned slot, const BackendTexture2D* texture,
        const BackendTextureViewDesc& view, unsigned samples) override {
        if (slot >= m_words.size()) return false;
        BackendTextureViewDesc window = view;
        // The companion's own float format, read unswizzled.
        window.pixel_format = PixelFormat::Unknown;
        window.swizzle = BackendViewSwizzle::Identity;
        window.component_mapping = 0;
        const MetalBackendTexture2D* source =
            texture != nullptr
                ? static_cast<const MetalBackendTexture2D*>(texture)
                      ->residency_companion()
                : nullptr;
        if (source == nullptr) {
            // Not tiled: a 1x1 texture of 1.0 in the view's shape.
            using Dim = BackendTextureViewDimension;
            const bool ms = samples > 1u;
            Dim dimension = view.dimension;
            if (dimension == Dim::Automatic) dimension = ms ? Dim::Texture2DMS : Dim::Texture2D;
            source = MetalBackendTexture2D::residency_dummy(dimension, samples);
            if (source == nullptr) return false;
            window = BackendTextureViewDesc{};
            window.dimension = dimension;
            window.mip_levels = 1;
            window.array_size =
                dimension == Dim::TextureCube || dimension == Dim::TextureCubeArray
                    ? 6u
                    : dimension == Dim::Texture2DMSArray ? 2u : 1u;
        }
        return set_texture(slot, source, window);
    }

    [[nodiscard]] bool set_residency_texture_3d(unsigned slot) override {
        return set_texture_3d(slot, MetalBackendTexture2D::residency_dummy_3d());
    }

    [[nodiscard]] bool set_texture_3d(unsigned slot,
                                      const BackendTexture3D* texture) override {
        if (slot >= slot_count()) return false;
        if (texture == nullptr) {
            clear_slot(slot);
            return true;
        }
        const auto* metal = static_cast<const MetalBackendTexture3D*>(texture);
        if (!metal->valid()) return false;
        void* handle = metal->native_handle();
        if (handle == nullptr) return false;
        @autoreleasepool {
            id<MTLTexture> mtl = (__bridge id<MTLTexture>)handle;
            return write_slot(slot, mtl.gpuResourceID._impl, handle);
        }
    }

    [[nodiscard]] bool set_buffer(unsigned slot, const BackendBuffer* buffer,
                                  u64 offset, u64* installed_address = nullptr) override {
        if (slot >= slot_count()) return false;
        if (buffer == nullptr) {
            if (installed_address != nullptr) return false;
            clear_slot(slot);
            return true;
        }
        // Metal buffer offsets are NSUInteger, which is pointer-width. On
        // arm64 that is 64 bits, so a byte past 4 GiB is a real binding. A
        // value that does not fit must not be truncated onto a low address;
        // the slot is left unchanged and the caller clears it.
        if constexpr (sizeof(NSUInteger) < sizeof(u64)) {
            if (offset > static_cast<u64>(~NSUInteger{0})) return false;
        }
        const auto* metal = static_cast<const MetalBackendBuffer*>(buffer);
        if (MetalSubmitQueue::relocating_capture()) {
            // A D3D11 deferred context translating a draw: the storage is
            // the list's to resolve when it executes (publish_relocated),
            // and the buffer is not touched now.
            return installed_address == nullptr && relocate_slot(slot, metal, nullptr, offset);
        }
        if (!metal->valid()) return false;
        // Tell the buffer it is about to be read by the GPU, exactly as the flat
        // bind path does. MetalBuffer renames its allocation on the next update
        // when it knows GPU work references the current one; without this it
        // overwrites in place, and every draw already queued reads the newest
        // contents instead of the ones it was recorded with.
        //
        // Found by the flat-vs-table differential on the `stress` scene, which
        // issues sixteen draws each preceded by UpdateSubresource on one
        // constant buffer: the table path drew one triangle where the flat path
        // drew sixteen. Nothing else in the corpus moved, and no unit test could
        // have seen it -- it needs several draws in one frame over one buffer.
        if (installed_address == nullptr) metal->note_gpu_bind();
        void* handle = metal->native_handle();
        if (handle == nullptr) return false;
        const usize gpu_offset = metal->native_offset();
        // What a write through this view can reach: from its first byte on,
        // until set_buffer_extent names the view's length.
        if (slot < m_slot_write.size()) {
            m_slot_write[slot] = {handle, static_cast<u64>(gpu_offset) + offset, ~u64{0}};
        }
        // Same MTLBuffer and same slice as the descriptor already stored.
        // gpuAddress does not change for a given handle, so the recorded
        // word is still right. note_gpu_bind still ran: a later Map(DISCARD)
        // must rename instead of overwriting this draw.
        if (buffer_slot_unchanged(slot, handle, nullptr, gpu_offset, offset)) {
            if (installed_address != nullptr) {
                const u64 address = m_words[slot];
                if (address <= offset) return false;
                metal->note_gpu_bind();
                *installed_address = address;
            }
            return true;
        }
        const auto address_from_base = [&](u64 base, u64& address) {
            const u64 slice = static_cast<u64>(gpu_offset);
            if (slice > ~u64{0} - base || offset > ~u64{0} - (base + slice)) {
                return false;
            }
            if (installed_address != nullptr && base + slice == 0) return false;
            address = base + slice + offset;
            return true;
        };
        namespace fp = frame_profile;
        const bool profile_address = m_explicit && fp::WindowResolveScope::active();
        const auto query_base = [&] {
            if (profile_address) [[unlikely]] fp::add(fp::Counter::WindowBufferBaseQueries);
            id<MTLBuffer> mtl = (__bridge id<MTLBuffer>)handle;
            return static_cast<u64>(mtl.gpuAddress);
        };
        if (m_explicit && switches::graphics_metal::metal_reuse_window_buffer_base.enabled()) {
            const SlotLock lock(*this);
            const auto write_locked = [&](u64 base) {
                u64 address = 0;
                if (!address_from_base(base, address)) return false;
                if (installed_address != nullptr) metal->note_gpu_bind();
                write_slot_locked(slot, address, handle, nullptr, false, nullptr);
                remember_buffer_slot(slot, handle, nullptr, gpu_offset, offset);
                if (installed_address != nullptr) *installed_address = address;
                return true;
            };
            BufferSlotCache& cached = m_buffer_cache[slot];
            const u64 word = m_words[slot];
            if (m_buffer_cached[slot] != 0 && cached.handle == handle && cached.storage == nullptr &&
                m_resources[slot] == handle && m_storage[slot] == nullptr &&
                cached.gpu_offset <= word && cached.user_offset <= word - cached.gpu_offset) {
                // A valid plain-buffer slot stored gpuAddress + slice +
                // user offset in the word. The retained native object is
                // still the one this bind resolved, even if its slice moved.
                const u64 base = word - cached.gpu_offset - cached.user_offset;
                if (profile_address) [[unlikely]] fp::add(fp::Counter::WindowBufferBaseHits);
                const bool return_address = installed_address != nullptr;
                const bool fast_word = return_address ? m_fast_typed_window_buffer_word
                                                      : m_fast_window_buffer_word;
                if (fast_word && !MetalSubmitQueue::thread_capturing()) {
                    u64 address = 0;
                    if (!address_from_base(base, address)) return false;
                    if (return_address) metal->note_gpu_bind();
                    // A valid retained plain-buffer entry cannot hold an
                    // acceleration structure or a deferred relocation.
                    // The handle and residency stay the same.
                    write_retained_word_locked(slot, address, true);
                    cached.gpu_offset = gpu_offset;
                    cached.user_offset = offset;
                    if (return_address) *installed_address = address;
                    if (profile_address) [[unlikely]] {
                        fp::add(return_address ? fp::Counter::WindowTypedBufferWordFastWrites
                                               : fp::Counter::WindowBufferWordFastWrites);
                    }
                    return true;
                }
                return write_locked(base);
            }
            @autoreleasepool { return write_locked(query_base()); }
        }
        @autoreleasepool {
            // A buffer descriptor is the GPU address, so the slice offset is
            // folded in here rather than bound separately as the flat path does.
            // A sum that does not fit in the 64-bit GPU address must not wrap.
            u64 address = 0;
            if (!address_from_base(query_base(), address)) return false;
            if (installed_address != nullptr) metal->note_gpu_bind();
            if (!write_slot(slot, address, handle)) return false;
            if (installed_address != nullptr) *installed_address = address;
        }
        remember_buffer_slot(slot, handle, nullptr, gpu_offset, offset);
        return true;
    }

    [[nodiscard]] bool set_texture_buffer(
        unsigned slot, const BackendTextureBuffer* view) override {
        if (slot >= slot_count()) return false;
        if (view == nullptr) {
            clear_slot(slot);
            return true;
        }
        if (MetalSubmitQueue::relocating_capture()) {
            // As set_buffer: the alias is rebuilt over the storage of the
            // splice, and not looked at now (the immediate context may be
            // rebuilding it on another thread).
            return relocate_slot(
                slot, nullptr,
                const_cast<MetalBackendTextureBuffer*>(
                    static_cast<const MetalBackendTextureBuffer*>(view)),
                0);
        }
        if (!view->valid()) return false;
        // The same resolution the flat path performs: rebuild the alias if the
        // buffer was renamed. And, as set_buffer, tell the buffer the GPU is
        // about to read it so a later DISCARD renames it rather than
        // overwriting what this draw was recorded with. A view with an
        // element bias (BackendTextureBuffer::element_bias) is the frontend's
        // to apply, as on the flat path.
        auto* metal = const_cast<MetalBackendTextureBuffer*>(
            static_cast<const MetalBackendTextureBuffer*>(view));
        void* handle = metal->native_shader_handle();
        if (handle == nullptr) return false;
        metal->note_gpu_bind();
        void* storage = metal->storage_handle();
        // The alias is one row over [bufferOffset, + bufferBytesPerRow) of
        // its storage: all a write through it can reach.
        if (slot < m_slot_write.size()) @autoreleasepool {
            id<MTLTexture> alias = (__bridge id<MTLTexture>)handle;
            m_slot_write[slot] =
                storage != nullptr && (__bridge void*)alias.buffer == storage
                    ? BufferWriteRange{storage, static_cast<u64>(alias.bufferOffset),
                                       static_cast<u64>(alias.bufferOffset) +
                                           static_cast<u64>(alias.bufferBytesPerRow)}
                    : BufferWriteRange{storage, 0, ~u64{0}};
        }
        if (buffer_slot_unchanged(slot, handle, storage, 0, 0)) return true;
        @autoreleasepool {
            // A texture buffer is an MTLTexture: a Tier-2 argument buffer
            // holds its resource id exactly as it holds any texture's.
            id<MTLTexture> mtl = (__bridge id<MTLTexture>)handle;
            if (!write_slot(slot, mtl.gpuResourceID._impl, handle, storage)) {
                return false;
            }
        }
        remember_buffer_slot(slot, handle, storage, 0, 0);
        return true;
    }

    void set_buffer_extent(unsigned slot, u64 bytes) override {
        if (slot >= m_slot_write.size()) return;
        BufferWriteRange& range = m_slot_write[slot];
        if (range.buffer == nullptr) return;
        range.end = bytes > ~u64{0} - range.begin ? ~u64{0} : range.begin + bytes;
    }

    /// The byte ranges a draw's write through this table can reach, one per
    /// buffer slot in reach (CsDraw::write_ranges): the bound view's window
    /// of its MTLBuffer where the slot records one, else the whole of what
    /// the slot holds. Recording thread, as the writes. A persistent table
    /// records no windows.
    void append_write_ranges(std::vector<BufferWriteRange>& out) const {
        const SlotLock lock(*this);
        const unsigned reach = reach_locked();
        for (unsigned slot = 0; slot < reach; ++slot) {
            // A typed-buffer slot writes its storage through the alias in
            // m_resources; a plain buffer slot writes m_resources itself.
            void* const written = slot < m_storage.size() && m_storage[slot] != nullptr
                                      ? m_storage[slot]
                                      : m_resources[slot];
            if (written == nullptr) continue;
            // The window holds only while the slot is still what the bind
            // that recorded it installed: the buffer cache names the same
            // buffer (or typed view storage) at the same offset. Anything
            // else counts as the whole buffer.
            if (slot >= m_slot_write.size() || m_buffer_cached[slot] == 0) {
                out.push_back(BufferWriteRange{written, 0, ~u64{0}});
                continue;
            }
            const BufferWriteRange& range = m_slot_write[slot];
            const BufferSlotCache& cached = m_buffer_cache[slot];
            const bool current =
                range.buffer == written &&
                (cached.storage != nullptr
                     ? cached.storage == written
                     : cached.handle == written &&
                           static_cast<u64>(cached.gpu_offset) + cached.user_offset == range.begin);
            out.push_back(current ? range : BufferWriteRange{written, 0, ~u64{0}});
        }
    }

    [[nodiscard]] bool set_sampler(unsigned slot,
                                   const BackendSamplerDesc& sampler) override {
        if (slot >= slot_count()) return false;
        MetalPassStateCache cache(m_device);
        void* state = cache.sampler_state(sampler);
        if (state == nullptr) return false;
        @autoreleasepool {
            id<MTLSamplerState> mtl = (__bridge id<MTLSamplerState>)state;
            // The cache owns its states for the process lifetime, so this slot
            // borrows rather than retains; passing null as the owned handle
            // keeps it out of the residency list, which samplers do not need.
            return write_slot(slot, mtl.gpuResourceID._impl, nullptr);
        }
    }

    /// Read on the thread that writes the table (the frontend's replay):
    /// no other thread writes a slot, so no lock is needed to see what this
    /// thread last left there.
    [[nodiscard]] bool slot_contents(unsigned slot, u64& word, const void*& owned,
                                     const void*& storage) const noexcept override {
        if (slot >= m_words.size()) return false;
        if (slot < m_relocated.size() && m_relocated[slot].active) return false;
        word = m_words[slot];
        owned = m_resources[slot];
        storage = slot < m_storage.size() ? m_storage[slot] : nullptr;
        return true;
    }

    void clear_slot(unsigned slot) override {
        if (slot >= m_words.size()) return;
        const frame_profile::WindowNativeSlotScope scope(
            frame_profile::Time::WindowNativeSlotClear,
            frame_profile::Counter::WindowNativeSlotClearCalls);
        const SlotLock lock(*this);
        forget_relocation(slot);
        mark_acceleration_structure(slot, false);
        if (m_resources[slot] != nullptr) {
            ++m_version;
            resident_changed(m_resources[slot], nullptr);
            CFRelease(m_resources[slot]);
            m_resources[slot] = nullptr;
        }
        if (m_storage[slot] != nullptr) {
            ++m_version;
            resident_changed(m_storage[slot], nullptr);
            CFRelease(m_storage[slot]);
            m_storage[slot] = nullptr;
        }
        if (m_words[slot] != 0) {
            m_words[slot] = 0;
            m_dirty = true;
            ++m_version;
            if (m_live_words != nullptr) m_live_words[slot] = 0;
        }
        forget_buffer_slot(slot);
    }

    void recycle(unsigned slots) override {
        if (m_live != nullptr) {
            // Persistent: the GPU reads the words in place.
            BackendDescriptorTable::recycle(slots);
            return;
        }
        const SlotLock lock(*this);
        slots = std::min<unsigned>(slots, static_cast<unsigned>(m_words.size()));
        const auto drop = [this](void*& held) {
            if (held == nullptr) return;
            resident_changed(held, nullptr);
            CFRelease(held);
            held = nullptr;
        };
        for (unsigned slot = 0; slot < slots; ++slot) {
            forget_relocation(slot);
            mark_acceleration_structure(slot, false);
            drop(m_resources[slot]);
            drop(m_storage[slot]);
            m_words[slot] = 0;
            forget_buffer_slot(slot);
        }
        ++m_version;
        m_dirty = true;
        m_published = {};
        m_published_words = 0;
        m_published_gen = 0;
        m_published_resident.clear();
        m_snapshot.reset();
        m_snapshot_contents.reset();
    }

    void set_capture_reach(unsigned slots) noexcept override {
        m_reach.store(slots, std::memory_order_relaxed);
    }

    /// A relocated draw's view of the table (a D3D11 deferred context
    /// translating it): the words and the resources they reach as they are
    /// now, and the buffer and typed-buffer slots in reach
    /// (set_capture_reach) as relocations, resolved at splice. Draws share
    /// one while the table is unchanged. Null for a table that cannot be
    /// relocated: a persistent one (its words are live for the GPU) or one
    /// holding acceleration structures (their residency is a token).
    [[nodiscard]] std::shared_ptr<const MetalRelocatedTable> publish_relocated(
        const std::shared_ptr<MetalDrawResources>& owner = {}) {
        const SlotLock lock(*this);
        if (m_words.empty() || m_device == nullptr || m_live != nullptr ||
            m_acceleration_structures != 0) {
            return nullptr;
        }
        const unsigned reach = std::min<unsigned>(
            m_reach.load(std::memory_order_relaxed),
            static_cast<unsigned>(m_words.size()));
        // Sources are frontend objects, not retained native handles. Reuse
        // only within one recording, whose holds prevent source-pointer ABA.
        if (m_snapshot_owner.owner_before(owner) || owner.owner_before(m_snapshot_owner)) {
            m_snapshot_owner = owner;
            for (auto& entry : m_recent_snapshots) entry.snapshot.reset();
            m_recent_cursor = 0;
            m_snapshot.reset();
            m_snapshot_version = ~u64{0};
        }
        if (m_snapshot && m_snapshot_version == m_version &&
            m_snapshot_reach == reach) {
            return m_snapshot;
        }
        const auto same_resident = [&](const std::vector<void*>& previous) {
            usize at = 0;
            const auto reached = [&](void* handle) {
                if (handle == nullptr) return true;
                return at < previous.size() && previous[at++] == handle;
            };
            for (unsigned slot = 0; slot < reach; ++slot) {
                if (!reached(m_resources[slot])) return false;
            }
            for (unsigned slot = 0; slot < reach && slot < m_storage.size(); ++slot) {
                if (!reached(m_storage[slot])) return false;
            }
            return at == previous.size();
        };
        if (owner) {
            const auto matches = [&](const MetalRelocatedTable& previous) {
                usize at = 0;
                for (unsigned slot = 0; slot < reach && m_relocated_slots != 0; ++slot) {
                    const Relocated& source = m_relocated[slot];
                    if (!source.active) continue;
                    if (at == previous.sources.size()) return false;
                    const auto& old = previous.sources[at++];
                    if (old.slot != slot || old.buffer != source.buffer ||
                        old.typed != source.typed || old.offset != source.offset) return false;
                }
                if (at != previous.sources.size() || previous.device != m_device ||
                    previous.words() != m_words) return false;
                return same_resident(previous.resident());
            };
            for (const auto& entry : m_recent_snapshots) {
                if (entry.reach != reach) continue;
                auto previous = entry.snapshot.lock();
                if (previous && matches(*previous)) {
                    m_snapshot = std::move(previous);
                    m_snapshot_version = m_version;
                    m_snapshot_reach = reach;
                    return m_snapshot;
                }
            }
        }
        auto snapshot = std::make_shared<MetalRelocatedTable>();
        snapshot->device = m_device;
        if (!m_snapshot_contents || m_snapshot_contents->words != m_words ||
            !same_resident(m_snapshot_contents->resident)) {
            auto contents = std::make_shared<MetalRelocatedTableContents>();
            contents->words = m_words;
            append_reached_locked(contents->resident);
            for (void* handle : contents->resident) CFRetain(handle);
            m_snapshot_contents = std::move(contents);
        }
        snapshot->contents = m_snapshot_contents;
        for (unsigned slot = 0; slot < reach && m_relocated_slots != 0; ++slot) {
            const Relocated& source = m_relocated[slot];
            if (!source.active) continue;
            MetalRelocatedTable::Source out{};
            out.slot = slot;
            out.buffer = source.buffer;
            out.typed = source.typed;
            out.offset = source.offset;
            snapshot->sources.push_back(out);
        }
        if (owner) {
            auto& entry = m_recent_snapshots[m_recent_cursor];
            entry.snapshot = snapshot;
            entry.reach = reach;
            m_recent_cursor = (m_recent_cursor + 1) % m_recent_snapshots.size();
        }
        m_snapshot = snapshot;
        m_snapshot_version = m_version;
        m_snapshot_reach = reach;
        return m_snapshot;
    }

    [[nodiscard]] bool set_acceleration_structure(
        unsigned slot, const BackendAccelerationStructure* structure) override {
        if (slot >= m_words.size()) return false;
        if (structure == nullptr) {
            clear_slot(slot);
            return true;
        }
        const auto* metal = static_cast<const MetalAccelerationStructure*>(structure);
        if (!metal->valid()) return false;
        return write_slot(slot, metal->resource_id(), metal->native_handle(), nullptr, true);
    }

    /// Some slot holds an acceleration structure: a draw binding this table
    /// declares every live bottom level resident too
    /// (metal_rt_bottom_level_token), since a top level reaches them.
    [[nodiscard]] bool holds_acceleration_structures() const {
        return m_acceleration_structures.load(std::memory_order_acquire) != 0;
    }

    [[nodiscard]] bool persistent() const noexcept { return m_live != nullptr; }
    /// BackendDescriptorTableDesc::explicit_ordering, with the residency set
    /// available: draws carry no residency token for this table.
    [[nodiscard]] bool explicit_ordering() const noexcept { return m_explicit; }

    void declare_shader_writes() override {
        m_shader_writes.store(true, std::memory_order_relaxed);
    }

    /// A persistent table's view for one draw: its own argument buffer,
    /// retained for the stream, and the token naming what it reaches.
    /// No lock: the argument buffer is the table's for life, and its slots are
    /// written in place whatever draws are being recorded.
    [[nodiscard]] void* publish_explicit(bool* has_acceleration_structures = nullptr) {
        if (m_live == nullptr) return nullptr;
        retain_cs_handle(m_live);
        if (has_acceleration_structures != nullptr) {
            *has_acceleration_structures = m_acceleration_structures.load(std::memory_order_acquire) != 0;
        }
        return m_live;
    }
    [[nodiscard]] void* publish_persistent(MetalResidentToken& token,
                                           bool* has_acceleration_structures = nullptr) {
        const SlotLock lock(*this);
        if (m_live == nullptr) return nullptr;
        token.log = m_log;
        token.count = m_log->size();
        token.writable = m_shader_writes.load(std::memory_order_relaxed);
        retain_cs_handle(m_live);
        if (has_acceleration_structures != nullptr) {
            *has_acceleration_structures = m_acceleration_structures.load(std::memory_order_acquire) != 0;
        }
        return m_live;
    }

    /// One draw's view of the table: the MTLBuffer to bind, or nullptr when
    /// it cannot be published. The resources the table reaches are appended
    /// to @p resident -- the encoder must mark them resident, because an
    /// argument buffer does not imply residency the way a direct binding
    /// does (without useResource the GPU faults or reads nothing). The
    /// buffer and every appended resource are retained for the stream, under
    /// this table's lock, so a slot rewritten concurrently cannot release one
    /// first. Appending in place: a per-draw snapshot vector was allocated,
    /// copied and freed for every table of every draw.
    [[nodiscard]] void* publish(std::vector<void*>& resident, usize& offset,
                                 bool* has_acceleration_structures = nullptr,
                                 bool profile_dispatch = false,
                                 bool fuse_resident_retain = false) {
        const SlotLock lock(*this);
        if (m_words.empty() || m_device == nullptr) return nullptr;
        // Slots a relocated capture wrote hold no word until a splice
        // resolves them: only publish_relocated publishes them.
        if (m_relocated_slots != 0) return nullptr;
        const u64 gen = MetalSubmitQueue::instance().recording_generation();
        if (!publish_words_locked(gen, profile_dispatch, reach_locked())) return nullptr;
        // Re-tag on every publish, not only when the contents changed. A clean
        // table hands the same slice to draw after draw; its slab must not be
        // judged retired while a more recent draw still references it (the
        // slab is pinned meanwhile, so the re-tag always lands first).
        m_published.slab->retag(gen);
        void* buffer = nullptr;
        {
            const frame_profile::Scope retain(frame_profile::Time::DispatchPublishRetain,
                                              profile_dispatch);
            if (fuse_resident_retain) {
                append_reached_locked<true>(resident);
            } else {
                const usize first = resident.size();
                append_reached_locked(resident);
                for (usize i = first; i < resident.size(); ++i) {
                    retain_cs_handle(resident[i]);
                }
            }
            buffer = m_published.buffer();
            retain_cs_handle(buffer);
        }
        offset = m_published.offset;
        if (has_acceleration_structures != nullptr) {
            *has_acceleration_structures = m_acceleration_structures.load(std::memory_order_acquire) != 0;
        }
        return buffer;
    }

    /// delta-record: publish() for recording generation @p gen without
    /// taking references -- the delta record takes them on what a draw
    /// carries. A clean table already published for @p gen hands back the
    /// same slice and residency without touching its slab (already tagged
    /// @p gen, which is what publish's re-tag guarantees).
    [[nodiscard]] void* publish_for(u64 gen, std::vector<void*>& resident,
                                    usize& offset) {
        const SlotLock lock(*this);
        if (m_words.empty() || m_device == nullptr) return nullptr;
        if (m_relocated_slots != 0) return nullptr;  // as publish()
        const unsigned reach = reach_locked();
        if (m_dirty || !m_published || m_published_gen != gen ||
            m_published_reach != reach) {
            // Only the words a draw binding this table can read: a 128-slot
            // t# table behind a shader declaring t0-t11 copied 1 KB per
            // republish (the D3D11 path republishes on every SRV or b#
            // change). No reach declared: the whole table.
            if (!publish_words_locked(gen, false, reach)) return nullptr;
            m_published.slab->retag(gen);
            m_published_gen = gen;
            m_published_reach = reach;
            m_published_resident.clear();
            append_reached_locked(m_published_resident);
        }
        resident.insert(resident.end(), m_published_resident.begin(),
                        m_published_resident.end());
        offset = m_published.offset;
        return m_published.buffer();
    }

private:
    [[nodiscard]] bool write_texture_slot(unsigned slot, void* handle) {
        @autoreleasepool {
            id<MTLTexture> texture = (__bridge id<MTLTexture>)handle;
            return write_slot(slot, texture.gpuResourceID._impl, handle);
        }
    }

    /// m_mutex for one operation, unless this thread already holds it for
    /// a run of writes (begin_update).
    class SlotLock {
    public:
        explicit SlotLock(const MetalBackendDescriptorTable& table)
            : m_table(table),
              m_held(table.m_update_owner.load(std::memory_order_relaxed) ==
                     this_thread_token()) {
            if (!m_held) m_table.m_mutex.lock();
        }
        ~SlotLock() {
            if (!m_held) m_table.m_mutex.unlock();
        }
        SlotLock(const SlotLock&) = delete;
        SlotLock& operator=(const SlotLock&) = delete;
    private:
        const MetalBackendDescriptorTable& m_table;
        bool m_held;
    };
    /// The thread holding m_mutex for a run of writes (begin_update), as
    /// this_thread_token(); 0 when none. Only that thread stores its own
    /// token, so no other thread can mistake the lock for its own.
    std::atomic<uintptr_t> m_update_owner{0};
    [[nodiscard]] static uintptr_t this_thread_token() noexcept {
        static thread_local const char token = 0;
        return reinterpret_cast<uintptr_t>(&token);
    }

    /// The slots a draw binding this table can read: the shaders' reach
    /// (set_capture_reach; the whole table unless a frontend narrows it).
    [[nodiscard]] unsigned reach_locked() const noexcept {
        return std::min<unsigned>(m_reach.load(std::memory_order_relaxed),
                                  static_cast<unsigned>(m_resources.size()));
    }

    /// What the slots in reach hold (m_resources then m_storage): the
    /// resources a draw must make resident. A slot past the reach keeps what
    /// an earlier shader bound there; no shader of this draw can read it.
    /// Declaring it anyway made it look sampled: a stale view of a depth or
    /// colour attachment ended the render pass at every draw.
    template <bool Retain = false>
    void append_reached_locked(std::vector<void*>& out) const {
        const unsigned reach = reach_locked();
        auto resource = m_resources.begin();
        const auto resources_end = resource + reach;
        auto storage = m_storage.begin();
        const auto storage_end = storage + std::min<usize>(reach, m_storage.size());
        if constexpr (!Retain) {
            out.reserve(out.size() + 2u * reach);
        } else if (out.capacity() == 0) {
            // Allocate only when the command first reaches a live handle.
            // Resume from the first hit so an empty prefix is visited once.
            const auto live = [](void* handle) { return handle != nullptr; };
            resource = std::find_if(resource, resources_end, live);
            if (resource == resources_end) {
                storage = std::find_if(storage, storage_end, live);
                if (storage == storage_end) return;
            }
            constexpr usize kInitialComputeResidents = 16;
            out.reserve(kInitialComputeResidents);
        }
        const auto append = [&](void* handle) {
            if (handle == nullptr) return;
            out.push_back(handle);
            if constexpr (Retain) retain_cs_handle(handle);
        };
        for (; resource != resources_end; ++resource) append(*resource);
        for (; storage != storage_end; ++storage) append(*storage);
    }

    [[nodiscard]] bool write_slot(unsigned slot, u64 word, void* owned,
                                  void* storage = nullptr,
                                  bool acceleration_structure = false) {
        const SlotLock lock(*this);
        write_slot_locked(slot, word, owned, storage, acceleration_structure, nullptr);
        return true;
    }

    /// Same retained resource and ownership. Caller holds the table lock.
    void write_retained_word_locked(unsigned slot, u64 word, bool publish_live) {
        if (m_words[slot] == word) return;
        m_words[slot] = word;
        m_dirty = true;
        ++m_version;
        if (m_live_words != nullptr && publish_live) m_live_words[slot] = word;
    }

    /// Caller holds the table lock. An explicit residency batch keeps the
    /// old references until their changes are recorded, and publishes live
    /// words together after residency changes commit.
    void write_slot_locked(unsigned slot, u64 word, void* owned, void* storage,
                           bool acceleration_structure,
                           std::vector<MetalResidency::SlotChange>* changes) {
        forget_relocation(slot);
        mark_acceleration_structure(slot, acceleration_structure);
        write_slot_payload_locked(slot, word, owned, storage, changes);
    }

    /// Caller holds the table lock and has handled relocation and AS metadata.
    void write_slot_payload_locked(unsigned slot, u64 word, void* owned, void* storage,
                                   std::vector<MetalResidency::SlotChange>* changes) {
        // The same resource and word are already published. Another
        // retain/release pair would only bounce the refcount; a later draw
        // that still names this slot must not pay that on every call.
        if (m_resources[slot] == owned && m_storage[slot] == storage) {
            write_retained_word_locked(slot, word, changes == nullptr);
            return;
        }
        ++m_version;
        forget_buffer_slot(slot);
        replace_slot_resource(m_resources[slot], owned, changes);
        replace_slot_resource(m_storage[slot], storage, changes);
        if (m_words[slot] != word) {
            m_words[slot] = word;
            m_dirty = true;
            if (m_live_words != nullptr && changes == nullptr) m_live_words[slot] = word;
        }
    }

    void replace_slot_resource(void*& current, void* next,
                               std::vector<MetalResidency::SlotChange>* changes) {
        if (current == next) return;
        if (next != nullptr) CFRetain(next);
        if (changes != nullptr) {
            // The batch owns the old slot reference until residency drops it.
            changes->push_back({current, next});
        } else {
            resident_changed(current, next);
            if (current != nullptr) CFRelease(current);
        }
        current = next;
    }

    /// One slot a relocated capture wrote: the buffer (at @c offset) or
    /// typed-buffer view it names, resolved at splice.
    struct Relocated {
        const MetalBackendBuffer* buffer{nullptr};
        MetalBackendTextureBuffer* typed{nullptr};
        u64 offset{0};
        bool active{false};
    };

    /// set_buffer / set_texture_buffer under a relocated capture: the slot
    /// names @p buffer at @p offset, or @p typed, neither resolved nor
    /// touched. What the slot held is dropped, and its word is 0 until a
    /// splice resolves it. A persistent table is written in place for the
    /// GPU and cannot wait for a splice: the capture fails.
    [[nodiscard]] bool relocate_slot(unsigned slot,
                                     const MetalBackendBuffer* buffer,
                                     MetalBackendTextureBuffer* typed,
                                     u64 offset) {
        if (m_live != nullptr) {
            MetalSubmitQueue::fail_relocated_capture(
                "a persistent descriptor table");
            return false;
        }
        const SlotLock lock(*this);
        Relocated& entry = m_relocated[slot];
        if (entry.active && entry.buffer == buffer && entry.typed == typed &&
            entry.offset == offset) {
            return true;
        }
        mark_acceleration_structure(slot, false);
        if (m_resources[slot] != nullptr) {
            CFRelease(m_resources[slot]);
            m_resources[slot] = nullptr;
        }
        if (m_storage[slot] != nullptr) {
            CFRelease(m_storage[slot]);
            m_storage[slot] = nullptr;
        }
        if (m_words[slot] != 0) {
            m_words[slot] = 0;
            m_dirty = true;
        }
        forget_buffer_slot(slot);
        if (!entry.active) ++m_relocated_slots;
        entry = Relocated{buffer, typed, offset, true};
        ++m_version;
        return true;
    }
    /// Caller holds m_mutex.
    void forget_relocation(unsigned slot) {
        if (m_relocated_slots == 0 || !m_relocated[slot].active) return;
        m_relocated[slot] = Relocated{};
        --m_relocated_slots;
        ++m_version;
    }

    /// Caller holds m_mutex.
    void mark_acceleration_structure(unsigned slot, bool on) {
        if (m_acceleration_slots.size() <= slot) {
            if (!on) return;
            m_acceleration_slots.resize(m_words.size(), 0);
        }
        if ((m_acceleration_slots[slot] != 0) == on) return;
        m_acceleration_slots[slot] = on ? 1 : 0;
        if (on) ++m_acceleration_structures;
        else --m_acceleration_structures;
    }

    /// Persistent tables: a slot stopped naming @p before and names @p after.
    /// The log gains a handle the first time any slot names it. Handles no
    /// slot names stay logged (declaring a resource the shader cannot reach
    /// is harmless) until they outnumber the live ones; then a fresh log of
    /// the live handles replaces it, and draws already recorded keep theirs.
    /// Caller holds m_mutex.
    void resident_changed(void* before, void* after) {
        if (m_explicit) {
            MetalResidency::instance().change(before, after);
            return;
        }
        if (m_log == nullptr || before == after) return;
        if (after != nullptr) {
            u32& refs = m_live_refs[after];
            if (refs++ == 0) {
                if (m_logged.insert(after).second) {
                    CFRetain(after);
                    m_log->append(after);
                } else if (m_dead_logged != 0) {
                    --m_dead_logged;
                }
            }
        }
        if (before != nullptr) {
            const auto it = m_live_refs.find(before);
            if (it != m_live_refs.end() && --it->second == 0) {
                m_live_refs.erase(it);
                ++m_dead_logged;
            }
        }
        if (m_dead_logged > kResidentLogSlack &&
            m_dead_logged > m_live_refs.size()) {
            auto fresh = std::make_shared<MetalResidentLog>();
            m_logged.clear();
            for (const auto& [handle, refs] : m_live_refs) {
                (void)refs;
                CFRetain(handle);
                fresh->append(handle);
                m_logged.insert(handle);
            }
            m_log = std::move(fresh);
            m_dead_logged = 0;
        }
    }

    /// A dirty (or never published) table's words into a fresh slab slice
    /// tagged @p gen, which becomes the published slice; the previous one
    /// stops pinning its slab. A clean table keeps its slice. Caller holds
    /// m_mutex.
    /// Publish the first @p words words (0: every slot). A clean table's
    /// slice is reused while it holds at least that many.
    [[nodiscard]] bool publish_words_locked(u64 gen, bool profile_dispatch = false,
                                            usize words = 0) {
        if (words == 0 || words > m_words.size()) words = m_words.size();
        if (!m_dirty && m_published && m_published_words >= words) return true;
        {
            const frame_profile::Scope slab(frame_profile::Time::DispatchPublishSlab,
                                            profile_dispatch);
            const usize bytes = words * sizeof(u64);
            MetalArgumentSlice slice = MetalArgumentSlabPool::instance().acquire(
                m_device, bytes, gen,
                MetalSubmitQueue::instance().completed_generation());
            if (!slice) return false;
            std::memcpy(slice.data(), m_words.data(), bytes);
            m_published = std::move(slice);
            m_published_words = words;
            m_dirty = false;
        }
        if (profile_dispatch) [[unlikely]] {
            frame_profile::add(frame_profile::Counter::DispatchPublishSlabSlices);
        }
        return true;
    }

    void* m_device{nullptr};
    mutable std::mutex m_mutex;
    /// One 8-byte descriptor per slot, in register order.
    std::vector<u64> m_words;
    /// Retained id<MTLResource> per slot, for residency. Null for an empty slot
    /// and for samplers, which the shared cache owns and which need no
    /// residency call.
    ZeroedSlots<void*> m_resources;
    /// Last buffer identity written into each slot. The recording thread is
    /// the only writer. A match means the stored GPU address is still the
    /// one set_buffer / set_texture_buffer would write.
    struct BufferSlotCache {
        void* handle{nullptr};
        void* storage{nullptr};
        usize gpu_offset{0};
        u64 user_offset{0};
    };
    ZeroedSlots<BufferSlotCache> m_buffer_cache;
    /// Whether the slot's entry there stands. Asked before the entry is
    /// touched, so that a slot without a buffer has none in memory.
    ZeroedSlots<u8> m_buffer_cached;
    /// What a write through each slot can reach (set_buffer,
    /// set_texture_buffer, set_buffer_extent); meaningful while its buffer
    /// is still the slot's (append_write_ranges checks). Empty in a
    /// persistent table.
    ZeroedSlots<BufferWriteRange> m_slot_write;

    [[nodiscard]] bool buffer_slot_unchanged(unsigned slot, void* handle,
                                             void* storage, usize gpu_offset,
                                             u64 user_offset) const {
        if (slot >= m_buffer_cached.size() || m_buffer_cached[slot] == 0) return false;
        const BufferSlotCache& slot_cache = m_buffer_cache[slot];
        return slot_cache.handle == handle &&
               slot_cache.storage == storage &&
               slot_cache.gpu_offset == gpu_offset &&
               slot_cache.user_offset == user_offset;
    }
    void remember_buffer_slot(unsigned slot, void* handle, void* storage,
                              usize gpu_offset, u64 user_offset) {
        if (slot >= m_buffer_cache.size()) return;
        m_buffer_cache[slot] = BufferSlotCache{handle, storage, gpu_offset, user_offset};
        m_buffer_cached[slot] = 1;
    }
    void forget_buffer_slot(unsigned slot) {
        if (slot < m_buffer_cached.size() && m_buffer_cached[slot] != 0) m_buffer_cached[slot] = 0;
    }
    /// For a typed-buffer slot, the retained MTLBuffer its alias texture reads
    /// and writes; declared resident with it so hazards order against it.
    ZeroedSlots<void*> m_storage;
    /// Explicit texture batches reuse this list while holding the table lock.
    /// No references remain in it after set_prepared_textures returns.
    std::vector<MetalResidency::SlotChange> m_prepared_residency_changes;
    /// The words draws bind while the table is clean. Pins its slab.
    MetalArgumentSlice m_published;
    bool m_dirty{true};
    /// publish_for: the generation last published for, and what that
    /// publish made resident (m_resources then m_storage, as publish()).
    u64 m_published_gen{0};
    std::vector<void*> m_published_resident;
    unsigned m_published_reach{0};
    /// How many leading words m_published holds (publish_words_locked).
    usize m_published_words{0};
    /// BackendDescriptorTableDesc::persistent: the argument buffer itself
    /// (retained) and its contents, which every write updates in place.
    void* m_live{nullptr};
    u64* m_live_words{nullptr};
    /// Slots holding an acceleration structure (set_acceleration_structure).
    std::vector<u8> m_acceleration_slots;
    /// Written under m_mutex.
    std::atomic<u32> m_acceleration_structures{0};
    /// What the slots reach, for draws' residency tokens (resident_changed).
    std::shared_ptr<MetalResidentLog> m_log;
    bool m_explicit{false};
    bool m_fast_window_buffer_word{false};
    bool m_fast_typed_window_buffer_word{false};
    /// declare_shader_writes: tokens ask for read and write usage.
    std::atomic<bool> m_shader_writes{false};
    std::unordered_map<void*, u32> m_live_refs;
    std::unordered_set<void*> m_logged;
    usize m_dead_logged{0};
    static constexpr usize kResidentLogSlack = 4096;
    /// Relocated capture: the slots it wrote (relocate_slot) and their
    /// count, the shaders' reach (set_capture_reach), a version every
    /// change of words, resources or relocations moves, and the last
    /// publish_relocated snapshot with the version and reach it was made at.
    /// Empty in a persistent table, which relocate_slot refuses.
    ZeroedSlots<Relocated> m_relocated;
    u32 m_relocated_slots{0};
    std::atomic<unsigned> m_reach{0};
    u64 m_version{0};
    std::shared_ptr<const MetalRelocatedTableContents> m_snapshot_contents;
    std::weak_ptr<MetalDrawResources> m_snapshot_owner;
    struct RecentSnapshot {
        std::weak_ptr<const MetalRelocatedTable> snapshot;
        unsigned reach{0};
    };
    std::array<RecentSnapshot, 8> m_recent_snapshots;
    usize m_recent_cursor{0};
    std::shared_ptr<const MetalRelocatedTable> m_snapshot;
    u64 m_snapshot_version{~u64{0}};
    unsigned m_snapshot_reach{0};
};

/// @p table as the kind the frontend writes in place, or null.
[[nodiscard]] inline const MetalHeldDescriptorTable* held_descriptor_table(
    const BackendDescriptorTable* table) noexcept {
    return static_cast<const MetalDescriptorTable*>(table)->held()
               ? static_cast<const MetalHeldDescriptorTable*>(table) : nullptr;
}

/// Which tables of a set range a publish call takes: residency is declared
/// in two halves (read-only, then written), and a table with
/// BackendDescriptorTableDesc::shader_writes belongs to the written half
/// whatever its set.
enum class DescriptorTableWrites : u8 { Any, ReadOnly, Written };

[[nodiscard]] inline bool descriptor_table_selected(const BackendDescriptorTable* table,
                                                    DescriptorTableWrites which) {
    if (table == nullptr) return false;
    if (which == DescriptorTableWrites::Any) return true;
    const bool writes = static_cast<const MetalDescriptorTable*>(table)->shader_writes();
    return writes == (which == DescriptorTableWrites::Written);
}

/// delta-record: publish_descriptor_tables for recording generation @p gen,
/// taking no references (MetalBackendDescriptorTable::publish_for).
[[nodiscard]] inline bool publish_descriptor_tables_for(
    const std::array<const BackendDescriptorTable*,
                     BACKEND_MAX_DESCRIPTOR_SETS>& tables,
    std::array<void*, BACKEND_MAX_DESCRIPTOR_SETS>& out_buffers,
    std::array<usize, BACKEND_MAX_DESCRIPTOR_SETS>& out_offsets,
    std::vector<void*>& out_resident,
    u64 gen, unsigned first_set = 0,
    unsigned last_set = BACKEND_MAX_DESCRIPTOR_SETS,
    DescriptorTableWrites which = DescriptorTableWrites::Any) {
    for (unsigned set = first_set; set < last_set &&
                                   set < BACKEND_MAX_DESCRIPTOR_SETS; ++set) {
        if (!descriptor_table_selected(tables[set], which)) continue;
        if (const auto* held = held_descriptor_table(tables[set])) {
            out_buffers[set] = held->buffer(out_resident, out_offsets[set]);
            continue;
        }
        auto* table = const_cast<MetalBackendDescriptorTable*>(
            static_cast<const MetalBackendDescriptorTable*>(tables[set]));
        // A persistent table's residency is a token, which a delta record
        // does not carry: such a draw is recorded whole. So is one that
        // reaches acceleration structures (their bottom levels' token).
        if (table->persistent() || table->holds_acceleration_structures()) return false;
        usize offset = 0;
        void* const buffer = table->publish_for(gen, out_resident, offset);
        if (buffer == nullptr) {
            VITREO_TRACE("[metal] descriptor set %u failed to publish\n", set);
            return false;
        }
        out_buffers[set] = buffer;
        out_offsets[set] = offset;
    }
    return true;
}

/// Publish one stage's descriptor tables into the command stream.
///
/// Returns false when a table was supplied but could not be published, which the
/// caller turns into a dropped draw: binding some of a shader's register spaces
/// and not others would render with whatever the missing ones last held.
/// Every handle handed out carries a reference: the draw's own, or with
/// @p owner one of its.
[[nodiscard]] inline bool publish_descriptor_tables(
    const std::array<const BackendDescriptorTable*,
                     BACKEND_MAX_DESCRIPTOR_SETS>& tables,
    std::array<void*, BACKEND_MAX_DESCRIPTOR_SETS>& out_buffers,
    std::array<usize, BACKEND_MAX_DESCRIPTOR_SETS>& out_offsets,
    std::vector<void*>& out_resident,
    unsigned first_set = 0,
    unsigned last_set = BACKEND_MAX_DESCRIPTOR_SETS,
    std::vector<MetalResidentToken>* out_tokens = nullptr,
    DescriptorTableWrites which = DescriptorTableWrites::Any,
    bool publish_one_lock = false, bool profile_dispatch = false,
    bool fuse_resident_retain = false, MetalDrawResources* owner = nullptr) {
    for (unsigned set = first_set; set < last_set &&
                                   set < BACKEND_MAX_DESCRIPTOR_SETS; ++set) {
        if (!descriptor_table_selected(tables[set], which)) continue;
        if (const auto* held = held_descriptor_table(tables[set])) {
            const usize first = out_resident.size();
            out_buffers[set] = held->buffer(out_resident, out_offsets[set]);
            const auto keep = [owner](void* handle) {
                if (owner != nullptr) owner->retain(handle);
                else retain_cs_handle(handle);
            };
            keep(out_buffers[set]);
            for (usize i = first; i < out_resident.size(); ++i) keep(out_resident[i]);
            continue;
        }
        auto* table = const_cast<MetalBackendDescriptorTable*>(
            static_cast<const MetalBackendDescriptorTable*>(tables[set]));
        const usize reached = out_resident.size();
        bool has_acceleration_structures = false;
        // Dispatch samples this alongside the descriptor words and residency.
        // The fallback keeps the original separate query for the A/B.
        bool* const acceleration =
            publish_one_lock ? &has_acceleration_structures : nullptr;
        if (table->persistent() && table->explicit_ordering()) {
            // Resident through the residency set, ordered by the
            // frontend's barriers: the buffer alone.
            void* const live = table->publish_explicit(acceleration);
            if (live == nullptr) return false;
            out_buffers[set] = live;
            out_offsets[set] = 0;
        } else if (table->persistent()) {
            // A heap window: its own buffer, and one token for everything
            // it reaches. A caller that cannot carry the token drops the
            // draw rather than bind resources it never made resident.
            MetalResidentToken token;
            void* const live =
                out_tokens != nullptr ? table->publish_persistent(token, acceleration) : nullptr;
            if (live == nullptr) {
                VITREO_TRACE("[metal] descriptor set %u failed to publish\n",
                             set);
                return false;
            }
            out_tokens->push_back(std::move(token));
            out_buffers[set] = live;
            out_offsets[set] = 0;
        } else {
            usize offset = 0;
            void* const buffer = table->publish(out_resident, offset, acceleration,
                                                profile_dispatch, fuse_resident_retain);
            if (buffer == nullptr) {
                VITREO_TRACE("[metal] descriptor set %u failed to publish\n", set);
                return false;
            }
            out_buffers[set] = buffer;
            out_offsets[set] = offset;
        }
        if (owner != nullptr) {
            owner->adopt(out_buffers[set]);
            for (usize i = reached; i < out_resident.size(); ++i) owner->adopt(out_resident[i]);
        }
        if (publish_one_lock ? has_acceleration_structures
                             : table->holds_acceleration_structures()) {
            // A top level's bottom levels are resident only by declaration.
            if (out_tokens == nullptr) return false;
            out_tokens->push_back(metal_rt_bottom_level_token());
        }
    }
    return true;
}

} // namespace vitreo::graphics
