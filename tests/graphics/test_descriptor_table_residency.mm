// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_descriptor_table_residency.mm
/// @brief What a descriptor table makes resident for a draw
///        (MetalBackendDescriptorTable::publish_for / publish /
///        publish_relocated).

#import <Metal/Metal.h>

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/backend_raytracing.hpp"
#include "graphics/metal/metal_argument_slab_pool.hpp"
#include "graphics/metal/metal_backend_descriptor_table.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_raytracing.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include <mach/mach.h>

using namespace vitreo::graphics;
using vitreo::u8;
using vitreo::u64;
using vitreo::usize;

namespace {

[[nodiscard]] std::unique_ptr<BackendTexture2D> value_texture(
    GraphicsBackendDevice& device, std::uint8_t value) {
    BackendTexture2DDesc td{};
    td.width = td.height = 1;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::R8Unorm;
    td.shader_resource = true;
    return device.create_texture_2d(td, &value, 1);
}

[[nodiscard]] BackendTextureViewDesc whole_texture_view() {
    BackendTextureViewDesc view{};
    view.dimension = BackendTextureViewDimension::Texture2D;
    view.mip_levels = 1;
    view.array_size = 1;
    return view;
}

[[nodiscard]] u64 footprint_bytes() {
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
        return 0;
    }
    return info.phys_footprint;
}

}  // namespace

// A draw makes resident what its shaders can reach, not every slot of the
// table: a slot past the reach keeps what an earlier shader bound there, and
// declaring it made a stale view of an attachment look sampled (ending the
// render pass at every draw). The reach is the whole table until a frontend
// narrows it.
TEST(DescriptorTable, ResidencyCoversOnlyTheSlotsInReach) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) {
        GTEST_SKIP() << "no Tier-2 argument buffers";
    }
    auto table = device.create_descriptor_table(
        {8, BackendDescriptorClass::Texture});
    ASSERT_NE(table, nullptr);
    auto* metal = static_cast<MetalBackendDescriptorTable*>(table.get());
    auto near = value_texture(device, 0x11);
    auto far = value_texture(device, 0x22);
    ASSERT_TRUE(near && far);
    const auto view = whole_texture_view();
    ASSERT_TRUE(table->set_texture(1, near.get(), view));
    ASSERT_TRUE(table->set_texture(6, far.get(), view));

    std::vector<void*> resident;
    usize offset = 0;
    ASSERT_NE(metal->publish_for(1, resident, offset), nullptr);
    EXPECT_EQ(resident.size(), 2u) << "the default reach is the whole table";

    table->set_capture_reach(4);
    resident.clear();
    ASSERT_NE(metal->publish_for(1, resident, offset), nullptr);
    EXPECT_EQ(resident.size(), 1u) << "slot 6 is past the reach";

    table->set_capture_reach(8);
    resident.clear();
    ASSERT_NE(metal->publish_for(1, resident, offset), nullptr);
    EXPECT_EQ(resident.size(), 2u);
}

TEST(DescriptorTable, ExplicitHeapWindowBufferBindingsTrackOffsetsAndReplacementStorage) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) GTEST_SKIP() << "no Tier-2 argument buffers";
    auto table = device.create_descriptor_table({.slot_count = 3,
        .slot_class = BackendDescriptorClass::Buffer, .persistent = true,
        .explicit_ordering = true});
    ASSERT_TRUE(table && table->valid());
    auto* metal = static_cast<MetalBackendDescriptorTable*>(table.get());
    if (!metal->explicit_ordering()) GTEST_SKIP() << "no Metal residency set";

    const BackendHeapDesc heap_desc{.size = 1u << 20, .cpu_visible = true,
                                    .buffers_only = true};
    auto first_heap = device.create_heap(heap_desc);
    auto second_heap = device.create_heap(heap_desc);
    ASSERT_TRUE(first_heap && first_heap->buffer() && second_heap && second_heap->buffer());
    BackendBufferDesc buffer_desc{};
    buffer_desc.byte_width = 256;
    buffer_desc.window = true;
    auto window = device.create_buffer(buffer_desc, nullptr);
    ASSERT_TRUE(window && window->set_window({first_heap->buffer(), 4096}));

    std::unique_ptr<void, decltype(&CFRelease)> live(metal->publish_explicit(), &CFRelease);
    ASSERT_TRUE(live);
    id<MTLBuffer> argument_buffer = (__bridge id<MTLBuffer>)live.get();
    const auto* words = static_cast<const u64*>([argument_buffer contents]);
    ASSERT_NE(words, nullptr);
    constexpr unsigned slot = 1;
    const auto check_binding = [&](u64 expected) {
        u64 word = 0;
        const void* native = nullptr;
        const void* storage = nullptr;
        EXPECT_TRUE(table->slot_contents(slot, word, native, storage));
        EXPECT_NE(native, nullptr);
        EXPECT_EQ(storage, nullptr);
        EXPECT_EQ(word, expected);
        EXPECT_EQ(words[slot], expected);
        EXPECT_EQ(words[0], 0u);
        EXPECT_EQ(words[2], 0u);
        return native;
    };

    const u64 first_address = window->device_address();
    ASSERT_NE(first_address, 0u);
    u64 installed_address = 0;
    ASSERT_TRUE(table->set_buffer(slot, window.get(), 32, &installed_address));
    EXPECT_EQ(installed_address, first_address + 32);
    const void* first_native = check_binding(first_address + 32);
    ASSERT_TRUE(table->set_buffer(slot, window.get(), 64, &installed_address));
    EXPECT_EQ(installed_address, first_address + 64);
    EXPECT_EQ(check_binding(first_address + 64), first_native);
    installed_address = 0;
    ASSERT_TRUE(table->set_buffer(slot, window.get(), 64, &installed_address));
    EXPECT_EQ(installed_address, first_address + 64);
    installed_address = 17;
    EXPECT_FALSE(table->set_buffer(slot, window.get(), ~u64{0}, &installed_address));
    EXPECT_EQ(installed_address, 17u);
    EXPECT_EQ(check_binding(first_address + 64), first_native);

    ASSERT_TRUE(window->set_window({first_heap->buffer(), 8192}));
    ASSERT_TRUE(table->set_buffer(slot, window.get(), 64, &installed_address));
    EXPECT_EQ(installed_address, first_address + 4096 + 64);
    EXPECT_EQ(check_binding(first_address + 4096 + 64), first_native);

    ASSERT_TRUE(window->set_window({second_heap->buffer(), 8192}));
    const u64 replacement_address = window->device_address();
    ASSERT_NE(replacement_address, 0u);
    ASSERT_NE(replacement_address, first_address + 4096);
    ASSERT_TRUE(table->set_buffer(slot, window.get(), 64, &installed_address));
    EXPECT_EQ(installed_address, replacement_address + 64);
    const void* second_native = check_binding(replacement_address + 64);
    EXPECT_NE(second_native, first_native);

    ASSERT_TRUE(table->set_buffer(slot, window.get(), 96));
    EXPECT_EQ(check_binding(replacement_address + 96), second_native);
    ASSERT_TRUE(window->set_window({first_heap->buffer(), 8192}));
    ASSERT_TRUE(table->set_buffer(slot, window.get(), 96));
    EXPECT_EQ(check_binding(first_address + 4096 + 96), first_native);
}

// A descriptor heap's window has up to a million slots in each of its regions.
// What the table keeps for buffer slots takes no memory for slots that hold a
// texture or nothing, and what only a table without live words uses takes none
// at all.
TEST(DescriptorTable, PersistentSlotWithoutABufferTakesFewBytes) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) GTEST_SKIP() << "no Tier-2 argument buffers";
    auto texture = value_texture(device, 0x33);
    ASSERT_TRUE(texture);
    const auto view = whole_texture_view();
    constexpr unsigned slots = 250'000;
    {
        // What the first table of a process creates once.
        auto first = device.create_descriptor_table({.slot_count = 4,
            .slot_class = BackendDescriptorClass::Texture, .persistent = true, .explicit_ordering = true});
        ASSERT_TRUE(first && first->valid() && first->set_texture(1, texture.get(), view));
    }
    const u64 before = footprint_bytes();
    auto table = device.create_descriptor_table({.slot_count = slots,
        .slot_class = BackendDescriptorClass::Texture, .persistent = true, .explicit_ordering = true});
    ASSERT_TRUE(table && table->valid());
    for (unsigned slot = 0; slot < slots; ++slot) {
        if (slot % 2 == 0) {
            table->clear_slot(slot);
        } else {
            ASSERT_TRUE(table->set_texture(slot, texture.get(), view));
        }
    }
    const u64 after = footprint_bytes();
    ASSERT_TRUE(before != 0 && after != 0);
    // The live word, its shadow, two handles and a flag are 33 bytes.
    EXPECT_LT(static_cast<double>(after > before ? after - before : 0) / slots, 48.0);
}

TEST(DescriptorTable, PublishedSparseSlotsRetainTypedViewsAndBackingStorageInOrder) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) GTEST_SKIP() << "no Tier-2 argument buffers";

    struct RetainedResources {
        std::vector<void*> handles;

        ~RetainedResources() {
            for (void* handle : handles) {
                if (handle != nullptr) CFRelease(handle);
            }
        }
    };

    for (const bool reserve_residents : {false, true}) {
        SCOPED_TRACE(reserve_residents);
        auto table = device.create_descriptor_table({8, BackendDescriptorClass::Texture});
        auto texture = value_texture(device, 0x33);
        BackendBufferDesc buffer_desc{};
        buffer_desc.byte_width = 256;
        buffer_desc.shader_resource = true;
        auto storage = device.create_buffer(buffer_desc, nullptr);
        auto far_storage = device.create_buffer(buffer_desc, nullptr);
        ASSERT_TRUE(table && texture && storage && far_storage);
        auto typed = device.create_texture_buffer(*storage, PixelFormat::R32Uint, 0, 8, false);
        auto far_typed = device.create_texture_buffer(*far_storage, PixelFormat::R32Uint, 0, 8,
                                                       false);
        ASSERT_TRUE(typed && typed->valid() && far_typed && far_typed->valid());
        ASSERT_TRUE(table->set_texture_buffer(1, typed.get()));
        ASSERT_TRUE(table->set_texture(2, texture.get(), whole_texture_view()));
        ASSERT_TRUE(table->set_texture_buffer(4, typed.get()));
        ASSERT_TRUE(table->set_texture_buffer(5, far_typed.get()));
        table->clear_slot(5);
        ASSERT_TRUE(table->set_texture_buffer(7, far_typed.get()));
        table->set_capture_reach(6);

        u64 typed_id = 0;
        u64 texture_id = 0;
        const void* typed_handle = nullptr;
        const void* texture_handle = nullptr;
        const void* typed_storage = nullptr;
        const void* unused_storage = nullptr;
        ASSERT_TRUE(table->slot_contents(1, typed_id, typed_handle, typed_storage));
        ASSERT_TRUE(table->slot_contents(2, texture_id, texture_handle, unused_storage));
        ASSERT_NE(typed_handle, nullptr);
        ASSERT_NE(typed_storage, nullptr);
        ASSERT_NE(texture_handle, nullptr);
        const std::vector<void*> expected{const_cast<void*>(typed_handle),
            const_cast<void*>(texture_handle), const_cast<void*>(typed_handle),
            const_cast<void*>(typed_storage), const_cast<void*>(typed_storage)};

        RetainedResources resident;
        usize offset = 0;
        auto* metal = static_cast<MetalBackendDescriptorTable*>(table.get());
        std::unique_ptr<void, decltype(&CFRelease)> published(
            metal->publish(resident.handles, offset, nullptr, false, reserve_residents),
            &CFRelease);
        ASSERT_TRUE(published);
        ASSERT_EQ(resident.handles, expected);
        id<MTLBuffer> old_storage = (__bridge id<MTLBuffer>)resident.handles[3];
        const auto storage_address = old_storage.gpuAddress;
        old_storage = nil;

        table->clear_slot(1);
        table->clear_slot(4);
        typed.reset();
        storage.reset();
        id<MTLTexture> published_view = (__bridge id<MTLTexture>)resident.handles[0];
        id<MTLBuffer> published_storage = (__bridge id<MTLBuffer>)resident.handles[3];
        EXPECT_EQ(published_view.gpuResourceID._impl, typed_id);
        EXPECT_EQ(published_storage.gpuAddress, storage_address);
    }
}

TEST(DescriptorTable, AccelerationStructureResidencySurvivesDescriptorReplacement) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) GTEST_SKIP() << "no Tier-2 argument buffers";
    auto* raytracing = device.raytracing();
    if (!raytracing) GTEST_SKIP() << "no Metal ray tracing";

    BackendRtBuild top_build{};
    top_build.top_level = true;
    top_build.instance_count = 1;
    BackendRtSizes top_sizes{};
    ASSERT_TRUE(raytracing->sizes(top_build, top_sizes));
    BackendRtBuild bottom_build{};
    bottom_build.geometries.resize(1);
    bottom_build.geometries.front().primitive_count = 1;
    BackendRtSizes bottom_sizes{};
    ASSERT_TRUE(raytracing->sizes(bottom_build, bottom_sizes));
    auto bottom = raytracing->create(bottom_sizes.structure, false);
    ASSERT_TRUE(bottom && bottom->valid());
    const void* const bottom_handle = static_cast<MetalAccelerationStructure*>(
        bottom.get())->native_handle();

    struct Publication {
        std::array<void*, BACKEND_MAX_DESCRIPTOR_SETS> buffers{};
        std::array<usize, BACKEND_MAX_DESCRIPTOR_SETS> offsets{};
        std::vector<void*> resident;
        std::vector<MetalResidentToken> tokens;

        ~Publication() {
            for (void* handle : buffers) if (handle != nullptr) CFRelease(handle);
            for (void* handle : resident) if (handle != nullptr) CFRelease(handle);
        }
    };

    for (const bool one_lock : {false, true}) {
        SCOPED_TRACE(one_lock);
        auto top = raytracing->create(top_sizes.structure, true);
        auto table = device.create_descriptor_table({2, BackendDescriptorClass::Texture});
        auto texture = value_texture(device, 0x33);
        ASSERT_TRUE(top && top->valid() && table && texture);
        auto* metal_top = static_cast<MetalAccelerationStructure*>(top.get());
        const auto old_id = metal_top->resource_id();
        ASSERT_TRUE(table->set_acceleration_structure(0, top.get()));
        const std::array<const BackendDescriptorTable*, BACKEND_MAX_DESCRIPTOR_SETS> tables{
            table.get()};
        const auto publish = [&](Publication& out) {
            return publish_descriptor_tables(tables, out.buffers, out.offsets, out.resident,
                0, 1, &out.tokens, DescriptorTableWrites::Any, one_lock);
        };
        std::array<void*, BACKEND_MAX_DESCRIPTOR_SETS> delta_buffers{};
        std::array<usize, BACKEND_MAX_DESCRIPTOR_SETS> delta_offsets{};
        std::vector<void*> delta_resident;
        EXPECT_FALSE(publish_descriptor_tables_for(tables, delta_buffers, delta_offsets,
            delta_resident, 1, 0, 1));

        Publication original;
        ASSERT_TRUE(publish(original));
        ASSERT_NE(original.buffers[0], nullptr);
        ASSERT_EQ(original.resident.size(), 1u);
        EXPECT_EQ(original.resident.front(), metal_top->native_handle());
        ASSERT_EQ(original.tokens.size(), 1u);
        ASSERT_TRUE(original.tokens.front().log);
        const auto prepared = texture->prepare_shader_view(whole_texture_view(), false, true);
        ASSERT_TRUE(prepared);
        const std::array views{prepared, prepared};
        ASSERT_TRUE(table->set_prepared_textures(0, views));
        top.reset();

        Publication replacement;
        ASSERT_TRUE(publish(replacement));
        ASSERT_NE(replacement.buffers[0], nullptr);
        EXPECT_TRUE(replacement.tokens.empty());
        ASSERT_EQ(replacement.resident.size(), views.size());
        EXPECT_NE(replacement.resident.front(), original.resident.front());
        EXPECT_EQ(replacement.resident[0], prepared.texture);
        EXPECT_EQ(replacement.resident[1], prepared.texture);
        EXPECT_TRUE(publish_descriptor_tables_for(tables, delta_buffers, delta_offsets,
            delta_resident, 1, 0, 1));

        id<MTLAccelerationStructure> old_top =
            (__bridge id<MTLAccelerationStructure>)original.resident.front();
        EXPECT_EQ(old_top.gpuResourceID._impl, old_id);
        u64 original_word = 0;
        std::memcpy(&original_word,
            static_cast<const u8*>([(__bridge id<MTLBuffer>)original.buffers[0] contents]) +
                original.offsets[0], sizeof(original_word));
        EXPECT_EQ(original_word, old_id);
        std::vector<void*> bottom_resident;
        const auto& original_token = original.tokens.front();
        original_token.log->read(0, original_token.count, bottom_resident);
        EXPECT_NE(std::find(bottom_resident.begin(), bottom_resident.end(), bottom_handle),
                  bottom_resident.end());
    }
}

TEST(DescriptorTable, PreparedTextureBatchReplacesDeferredBufferBinding) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) GTEST_SKIP() << "no Tier-2 argument buffers";
    if (!device.supports_relocated_capture()) GTEST_SKIP() << "no relocated capture";
    auto table = device.create_descriptor_table({2, BackendDescriptorClass::Texture});
    auto list = device.create_command_list();
    auto first = value_texture(device, 0x11);
    auto second = value_texture(device, 0x22);
    BackendBufferDesc desc{};
    desc.byte_width = 256;
    auto buffer = device.create_buffer(desc, nullptr);
    ASSERT_TRUE(table && list && first && second && buffer);

    ASSERT_TRUE(list->begin_relocated_capture());
    const bool bound = table->set_buffer(0, buffer.get(), 16);
    ASSERT_TRUE(list->end_capture());
    ASSERT_TRUE(bound);
    auto* metal = static_cast<MetalBackendDescriptorTable*>(table.get());
    const auto original = metal->publish_relocated();
    ASSERT_TRUE(original);
    ASSERT_EQ(original->sources.size(), 1u);
    EXPECT_EQ(original->sources[0].slot, 0u);
    EXPECT_EQ(original->sources[0].buffer, buffer.get());
    EXPECT_EQ(original->sources[0].offset, 16u);

    const std::array views{first->prepare_shader_view(whole_texture_view(), false, true),
                           second->prepare_shader_view(whole_texture_view(), false, true)};
    ASSERT_TRUE(views[0] && views[1]);
    ASSERT_TRUE(table->set_prepared_textures(0, views));
    const auto replacement = metal->publish_relocated();
    ASSERT_TRUE(replacement);
    EXPECT_TRUE(replacement->sources.empty());
    ASSERT_EQ(replacement->resident().size(), views.size());
    for (usize i = 0; i < views.size(); ++i) {
        EXPECT_EQ(replacement->words()[i], views[i].gpu_resource_id);
        EXPECT_EQ(replacement->resident()[i], views[i].texture);
    }
    std::vector<void*> resident;
    usize offset = 0;
    ASSERT_NE(metal->publish_for(1, resident, offset), nullptr);
    EXPECT_EQ(resident, replacement->resident());
    EXPECT_EQ(original->sources.size(), 1u);
    EXPECT_EQ(original->words()[0], 0u);
}


// Published table versions are slices of shared slabs (MetalArgumentSlabPool).
// The binding contract: each slice starts at an offset Metal accepts for a
// buffer binding (the 256-byte constant-buffer offset quantum, which also
// satisfies the pointer argument alignment), slices never overlap, and a slab
// is reset only when the generation of every slice in it has completed and
// no clean table still pins it.
namespace {

[[nodiscard]] void* metal_device_handle() {
    auto& device = MetalDevice::instance();
    if (!device.available() || !device.supports_descriptor_tables()) return nullptr;
    return device.native_device();
}

// Slices until one lands in a slab other than @p current. Holds no slab.
[[nodiscard]] const MetalArgumentSlab* fill_past(MetalArgumentSlabPool& pool, void* device,
                                                 const MetalArgumentSlab* current, u64 tag,
                                                 u64 completed) {
    for (usize i = 0; i < MetalArgumentSlabPool::kSlabBytes / 256 + 1; ++i) {
        const MetalArgumentSlice next = pool.acquire(device, 64, tag, completed);
        if (!next) return nullptr;
        if (next.slab.get() != current) return next.slab.get();
    }
    return nullptr;
}

}  // namespace

TEST(ArgumentSlabPool, SmallTablesShareOneBufferAtAlignedDisjointOffsets) {
    void* device = metal_device_handle();
    if (device == nullptr) GTEST_SKIP() << "no Tier-2 argument buffers";
    MetalArgumentSlabPool pool;
    const MetalArgumentSlice a = pool.acquire(device, 16, 5, 0);
    const MetalArgumentSlice b = pool.acquire(device, 1032, 5, 0);
    const MetalArgumentSlice c = pool.acquire(device, 8, 6, 0);
    ASSERT_TRUE(a && b && c);
    EXPECT_EQ(a.buffer(), b.buffer());
    EXPECT_EQ(b.buffer(), c.buffer());
    for (const auto* s : {&a, &b, &c}) EXPECT_EQ(s->offset % 256, 0u);
    EXPECT_GE(b.offset, a.offset + 16);
    EXPECT_GE(c.offset, b.offset + 1032);
    EXPECT_EQ(a.slab->tag.load(), 6u) << "a slab carries its newest reader";
    std::memset(a.data(), 0xAA, 16);
    std::memset(b.data(), 0xBB, 1032);
    std::memset(c.data(), 0xCC, 8);
    @autoreleasepool {
        auto* bytes = static_cast<const u8*>(
            [(__bridge id<MTLBuffer>)a.buffer() contents]);
        EXPECT_EQ(bytes[a.offset + 15], 0xAA);
        EXPECT_EQ(bytes[b.offset], 0xBB);
        EXPECT_EQ(bytes[b.offset + 1031], 0xBB);
        EXPECT_EQ(bytes[c.offset], 0xCC);
    }
}

TEST(ArgumentSlabPool, SlabInFlightIsNeverReset) {
    void* device = metal_device_handle();
    if (device == nullptr) GTEST_SKIP() << "no Tier-2 argument buffers";
    MetalArgumentSlabPool pool;
    // No holder keeps a slice: only the generation protects the slab.
    const MetalArgumentSlab* first = pool.acquire(device, 64, 10, 0).slab.get();
    ASSERT_NE(first, nullptr);
    // Fill it and roll over while generation 10 is still in flight.
    const MetalArgumentSlab* second = fill_past(pool, device, first, 10, 9);
    ASSERT_NE(second, nullptr);
    EXPECT_NE(second, first);
    // Roll over again with generation 10 complete: the oldest slab returns,
    // reset to offset zero and retagged.
    const MetalArgumentSlab* third = fill_past(pool, device, second, 11, 10);
    EXPECT_EQ(third, first);
    const MetalArgumentSlice slice = pool.acquire(device, 64, 12, 10);
    ASSERT_TRUE(slice);
    EXPECT_EQ(slice.slab.get(), first);
    EXPECT_EQ(slice.offset, 256u) << "second slice after the reset";
    EXPECT_EQ(first->tag.load(), 12u);
}

TEST(ArgumentSlabPool, PinnedSlabIsNotResetAfterItsGenerationCompletes) {
    void* device = metal_device_handle();
    if (device == nullptr) GTEST_SKIP() << "no Tier-2 argument buffers";
    MetalArgumentSlabPool pool;
    // A clean table keeps its slice and hands it out again later.
    const MetalArgumentSlice pinned = pool.acquire(device, 64, 3, 0);
    ASSERT_TRUE(pinned);
    const MetalArgumentSlab* second = fill_past(pool, device, pinned.slab.get(), 3, 0);
    ASSERT_NE(second, nullptr);
    // Generation 3 has completed: the first slab is retired but pinned, so
    // the rollover passes over it (the second is still in flight at 4).
    const MetalArgumentSlab* third = fill_past(pool, device, second, 4, 3);
    ASSERT_NE(third, nullptr);
    EXPECT_NE(third, pinned.slab.get());
}

TEST(ArgumentSlabPool, TableLargerThanASlabGetsItsOwn) {
    void* device = metal_device_handle();
    if (device == nullptr) GTEST_SKIP() << "no Tier-2 argument buffers";
    MetalArgumentSlabPool pool;
    const usize bytes = MetalArgumentSlabPool::kSlabBytes + 8;
    const MetalArgumentSlice big = pool.acquire(device, bytes, 1, 0);
    const MetalArgumentSlice small = pool.acquire(device, 8, 1, 0);
    ASSERT_TRUE(big && small);
    EXPECT_EQ(big.offset, 0u);
    EXPECT_GE(big.slab->capacity, bytes);
    EXPECT_NE(big.buffer(), small.buffer());
    EXPECT_FALSE(pool.acquire(device, 12, 1, 0)) << "not a whole number of words";
}

// A table's versions: a clean table republished hands out the same slice; a
// rewritten one gets a fresh slice and the old slice's words stay intact for
// the draws that bound them.
TEST(DescriptorTable, PublishedVersionsAreDistinctSlabSlices) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) {
        GTEST_SKIP() << "no Tier-2 argument buffers";
    }
    auto table = device.create_descriptor_table({2, BackendDescriptorClass::Texture});
    ASSERT_NE(table, nullptr);
    auto* metal = static_cast<MetalBackendDescriptorTable*>(table.get());
    auto first = value_texture(device, 0x11);
    auto second = value_texture(device, 0x22);
    ASSERT_TRUE(first && second);
    const auto view = whole_texture_view();
    ASSERT_TRUE(table->set_texture(0, first.get(), view));
    std::vector<void*> resident;
    usize offset_a = 0;
    void* const a = metal->publish_for(1, resident, offset_a);
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(offset_a % 256, 0u);
    u64 words_a[2]{};
    @autoreleasepool {
        std::memcpy(words_a,
                    static_cast<const u8*>([(__bridge id<MTLBuffer>)a contents]) + offset_a,
                    sizeof(words_a));
    }
    EXPECT_NE(words_a[0], 0u);
    usize offset_clean = 0;
    EXPECT_EQ(metal->publish_for(2, resident, offset_clean), a);
    EXPECT_EQ(offset_clean, offset_a) << "a clean table republishes nothing";

    ASSERT_TRUE(table->set_texture(0, second.get(), view));
    usize offset_b = 0;
    void* const b = metal->publish_for(2, resident, offset_b);
    ASSERT_NE(b, nullptr);
    EXPECT_FALSE(b == a && offset_b == offset_a);
    @autoreleasepool {
        u64 still_a[2]{};
        std::memcpy(still_a,
                    static_cast<const u8*>([(__bridge id<MTLBuffer>)a contents]) + offset_a,
                    sizeof(still_a));
        EXPECT_EQ(std::memcmp(still_a, words_a, sizeof(words_a)), 0);
        u64 words_b[2]{};
        std::memcpy(words_b,
                    static_cast<const u8*>([(__bridge id<MTLBuffer>)b contents]) + offset_b,
                    sizeof(words_b));
        EXPECT_NE(words_b[0], words_a[0]);
    }
}

// A recycled table starts its next use empty but for the slots its owner
// keeps, and the slice an already recorded draw captured does not change.
TEST(DescriptorTable, RecycledTableIsEmptyAndLeavesRecordedSlicesAlone) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) {
        GTEST_SKIP() << "no Tier-2 argument buffers";
    }
    auto table = device.create_descriptor_table({4, BackendDescriptorClass::Texture});
    ASSERT_NE(table, nullptr);
    auto* metal = static_cast<MetalBackendDescriptorTable*>(table.get());
    auto first = value_texture(device, 0x11);
    auto kept = value_texture(device, 0x22);
    ASSERT_TRUE(first && kept);
    ASSERT_TRUE(table->set_texture(0, first.get(), whole_texture_view()));
    ASSERT_TRUE(table->set_texture(3, kept.get(), whole_texture_view()));

    std::vector<void*> resident;
    usize recorded_offset = 0;
    void* recorded = metal->publish_for(1, resident, recorded_offset);
    ASSERT_NE(recorded, nullptr);
    EXPECT_EQ(resident.size(), 2u);
    const auto words = [](void* buffer, usize offset) {
        std::array<u64, 4> out{};
        std::memcpy(out.data(),
                    static_cast<const u8*>([(__bridge id<MTLBuffer>)buffer contents]) + offset,
                    sizeof(out));
        return out;
    };
    const auto before = words(recorded, recorded_offset);
    ASSERT_NE(before[0], 0u);
    ASSERT_NE(before[3], 0u);

    table->recycle(3);
    EXPECT_EQ(words(recorded, recorded_offset), before) << "a recorded draw changed";

    resident.clear();
    usize offset = 0;
    void* next = metal->publish_for(1, resident, offset);
    ASSERT_NE(next, nullptr);
    EXPECT_TRUE(next != recorded || offset != recorded_offset);
    EXPECT_EQ(resident.size(), 1u) << "the cleared texture is still held";
    EXPECT_EQ(words(next, offset), (std::array<u64, 4>{0, 0, 0, before[3]}));
    EXPECT_EQ(words(recorded, recorded_offset), before);
}

// BackendDescriptorTableDesc::held_by_frontend: the words live where the GPU
// reads them. A draw is handed that memory itself, and the names of the
// textures passes are ordered by, and nothing else.
TEST(DescriptorTable, HeldTableIsReadInPlaceAndNamesOnlyAttachments) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) GTEST_SKIP() << "no Tier-2 argument buffers";
    const auto create = [&] {
        return device.create_descriptor_table({.slot_count = 4,
            .slot_class = BackendDescriptorClass::Buffer, .held_by_frontend = true});
    };
    auto table = create();
    auto other = create();
    ASSERT_TRUE(table && table->valid() && other && other->valid());
    auto* metal = held_descriptor_table(static_cast<MetalDescriptorTable*>(table.get()));
    if (metal == nullptr) GTEST_SKIP() << "no Metal residency set";
    EXPECT_EQ(table->slot_count(), 4u);
    ASSERT_NE(table->words(), nullptr);
    EXPECT_NE(table->words(), other->words());

    std::vector<void*> named;
    usize offset = 0;
    const auto gpu_words = [&] {
        named.clear();
        id<MTLBuffer> buffer = (__bridge id<MTLBuffer>)metal->buffer(named, offset);
        return reinterpret_cast<const u64*>(static_cast<const u8*>([buffer contents]) + offset);
    };
    EXPECT_EQ(gpu_words(), table->words()) << "a copy";
    for (unsigned slot = 0; slot < 4; ++slot) EXPECT_EQ(gpu_words()[slot], 0u);

    // Memory that is resident for good: only its address is held.
    auto heap = device.create_heap({.size = 1u << 20, .cpu_visible = true,
                                    .buffers_only = true, .always_resident = true});
    ASSERT_TRUE(heap && heap->buffer());
    const u64 address = heap->buffer()->device_address();
    ASSERT_NE(address, 0u);
    ASSERT_TRUE(table->set_buffer(0, heap->buffer(), 512));
    table->words()[1] = address + 1024;
    EXPECT_EQ(gpu_words()[0], address + 512);
    EXPECT_EQ(gpu_words()[1], address + 1024);
    EXPECT_TRUE(named.empty());
    ASSERT_TRUE(table->set_sampler(3, BackendSamplerDesc{}));
    EXPECT_EQ(gpu_words()[3], device.sampler_word(BackendSamplerDesc{}));

    // A texture with memory of its own is named until its slot is rewritten.
    auto texture = value_texture(device, 0x33);
    ASSERT_TRUE(texture);
    ASSERT_TRUE(table->set_texture(2, texture.get(), whole_texture_view()));
    EXPECT_NE(gpu_words()[2], 0u);
    ASSERT_EQ(named.size(), 1u);
    ASSERT_TRUE(table->set_texture(2, texture.get(), whole_texture_view()));
    (void)gpu_words();
    EXPECT_EQ(named.size(), 1u) << "named twice";
    u64 word = 0;
    const void *owned = nullptr, *storage = nullptr;
    ASSERT_TRUE(table->slot_contents(2, word, owned, storage));
    EXPECT_EQ(owned, named.front());
    EXPECT_FALSE(table->slot_contents(4, word, owned, storage));
    table->clear_slot(2);
    EXPECT_EQ(gpu_words()[2], 0u);
    EXPECT_TRUE(named.empty());

    // The next owner: the first slots empty, the rest kept.
    ASSERT_TRUE(table->set_texture(2, texture.get(), whole_texture_view()));
    table->recycle(3);
    for (unsigned slot = 0; slot < 3; ++slot) EXPECT_EQ(gpu_words()[slot], 0u);
    EXPECT_NE(gpu_words()[3], 0u);
    EXPECT_TRUE(named.empty());
}
