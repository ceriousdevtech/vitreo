// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_descriptor_tables.cpp
/// @brief Argument-buffer descriptor tables: the layout contract and the GPU.
///
/// D3D register spaces are far wider than Metal's flat per-stage argument
/// namespace. A shader may read t0..t127 and b0..b13; Metal allows 31 buffer
/// arguments per stage, and the whole b#/t#/u#/input-assembler layout has to
/// share them. Argument buffers collapse a whole register space into one buffer
/// argument, which is the only way the full contract fits -- and the same
/// primitive is what a D3D12 descriptor heap is.
///
/// The thing that has to be right is the LAYOUT. The host writes descriptors at
/// byte offsets and the shader reads them by `[[id(n)]]`; if the two disagree the
/// shader samples the wrong resource and the draw still succeeds. So these tests
/// assert the layout against a real GPU rather than against a comment.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/glsl_to_spirv.hpp"
#include "graphics/shaders/spirv_dispatch_base.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

using namespace vitreo::graphics;

TEST(DescriptorTable, MalformedSpirvReturnsTranslationError) {
    constexpr vitreo::u32 incomplete_module[] = {
        0x07230203, 0x00010000, 0, 1, 0,
    };
    std::string metal_entry = "stale";
    const auto shader = compile_spirv_to_msl(incomplete_module, std::size(incomplete_module),
        ShaderStage::Compute, {}, "main", &metal_entry);
    EXPECT_FALSE(shader.valid());
    EXPECT_FALSE(shader.failure.empty());
    EXPECT_TRUE(metal_entry.empty());
    EXPECT_EQ(reflect_spirv(incomplete_module, std::size(incomplete_module)).total_resource_count(), 0u);
}

TEST(DescriptorTable, ScalarPackedStorageBufferPreservesVulkanByteOffsets) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    constexpr auto source = R"(
#version 450
#extension GL_EXT_scalar_block_layout : require
layout(local_size_x = 1) in;
struct Element { float a; vec3 b; float tail; };
layout(scalar, set = 0, binding = 0) buffer Storage { Element values[2]; } storage;
void main() {
    storage.values[1].b = vec3(11.0, 12.0, 13.0);
    storage.values[1].tail = 14.0;
}
)";
    glsl_compiler_init();
    GlslCompileOptions options{};
    options.vulkan_semantics = true;
    std::vector<vitreo::u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(source, ShaderStage::Compute, options, spirv));
    const auto shader = compile_spirv_to_msl(spirv.data(), spirv.size(), ShaderStage::Compute);
    ASSERT_TRUE(shader.valid()) << shader.failure;
    ASSERT_EQ(shader.bindings.size(), 1u);
    const auto slot = shader.bindings.front().mtl_index;
    ASSERT_LT(slot, BACKEND_MAX_COMPUTE_BUFFERS);

    BackendComputePipelineDesc desc{};
    desc.compute_shader_msl = shader.msl_text();
    desc.compute_entry_point = "main0";
    auto pipeline = device.create_compute_pipeline(desc);
    ASSERT_TRUE(pipeline && pipeline->valid()) << shader.msl_text();
    BackendHeapDesc memory{};
    memory.size = 4096;
    memory.cpu_visible = memory.buffers_only = true;
    auto heap = device.create_heap(memory);
    ASSERT_TRUE(heap && heap->host_pointer() && heap->buffer());
    std::array<vitreo::u32, 12> words;
    words.fill(0xA5A5A5A5u);
    std::memcpy(heap->host_pointer(), words.data(), sizeof(words));

    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = call.group_count_y = call.group_count_z = 1;
    call.buffers[slot] = heap->buffer();
    ASSERT_TRUE(device.dispatch(call));
    ASSERT_TRUE(device.wait_idle());
    auto expected = words;
    for (unsigned i = 6; i < 10; ++i) expected[i] = std::bit_cast<vitreo::u32>(11.0f + static_cast<float>(i - 6));
    std::memcpy(words.data(), heap->host_pointer(), sizeof(words));
    EXPECT_EQ(words, expected);
}

TEST(DescriptorTable, ScalarPackedUniformAndPushConstantsPreserveVulkanByteOffsets) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    constexpr auto source = R"(
#version 450
#extension GL_EXT_scalar_block_layout : require
layout(local_size_x = 1) in;
struct Element { float a; vec3 b; float tail; };
layout(scalar, set = 0, binding = 0) uniform Uniform { Element values[2]; } uniforms;
layout(scalar, push_constant) uniform Push { Element values[2]; } push;
layout(std430, set = 5, binding = 7) buffer Result { float values[4]; } result;
void main() {
    result.values[0] = uniforms.values[1].b.y;
    result.values[1] = uniforms.values[1].tail;
    result.values[2] = push.values[1].b.z;
    result.values[3] = push.values[1].tail;
}
)";
    glsl_compiler_init();
    GlslCompileOptions options{};
    options.vulkan_semantics = true;
    std::vector<vitreo::u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(source, ShaderStage::Compute, options, spirv));
    std::string metal_entry;
    std::pair<vitreo::usize, vitreo::usize> push_span;
    const auto shader = compile_spirv_to_msl(spirv.data(), spirv.size(), ShaderStage::Compute,
                                            {}, "main", &metal_entry, &push_span);
    ASSERT_TRUE(shader.valid()) << shader.failure;
    ASSERT_TRUE(shader.uses_push_constants);
    ASSERT_EQ(metal_entry, "main0");
    EXPECT_EQ(push_span.first, 0u);
    EXPECT_EQ(push_span.second, 40u);

    BackendComputePipelineDesc desc{};
    desc.compute_shader_msl = shader.msl_text();
    desc.compute_entry_point = metal_entry;
    auto pipeline = device.create_compute_pipeline(desc);
    ASSERT_TRUE(pipeline && pipeline->valid()) << shader.msl_text();
    const std::array<float, 10> uniform{11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
    const std::array<float, 10> push{21, 22, 23, 24, 25, 26, 27, 28, 29, 30};
    BackendBufferDesc uniform_desc{};
    uniform_desc.byte_width = sizeof(uniform);
    uniform_desc.constant_buffer = true;
    auto uniform_buffer = device.create_buffer(uniform_desc, uniform.data());
    ASSERT_TRUE(uniform_buffer && uniform_buffer->valid());
    BackendHeapDesc output_desc{};
    output_desc.size = 4096;
    output_desc.cpu_visible = output_desc.buffers_only = true;
    auto output = device.create_heap(output_desc);
    ASSERT_TRUE(output && output->host_pointer() && output->buffer());

    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = call.group_count_y = call.group_count_z = 1;
    call.constants = push.data();
    call.constants_size = sizeof(push);
    ASSERT_EQ(shader.bindings.size(), 2u);
    for (const auto& binding : shader.bindings) {
        ASSERT_LT(binding.mtl_index, call.buffers.size());
        call.buffers[binding.mtl_index] = binding.set == 0 ? uniform_buffer.get() : output->buffer();
    }
    ASSERT_TRUE(device.dispatch(call));
    ASSERT_TRUE(device.wait_idle());
    std::array<float, 4> actual{};
    std::memcpy(actual.data(), output->host_pointer(), sizeof(actual));
    const std::array<float, 4> expected{18, 20, 29, 30};
    EXPECT_EQ(actual, expected);
}

namespace {

/// Compute shader declaring a wide t# space, mirroring what our DXBC translator
/// emits: one declaration per D3D register, set 1 for t#, set 2 for s#, set 3
/// for u#. `SLOTS` of them, so the top slot is far past Metal's flat limit.
[[nodiscard]] std::string wide_srv_compute_source(unsigned slots,
                                                 unsigned read_slot) {
    std::string src = "#version 450\n";
    src += "layout(local_size_x = 1) in;\n";
    for (unsigned i = 0; i < slots; ++i) {
        src += "layout(set = 1, binding = " + std::to_string(i) +
               ") uniform texture2D t" + std::to_string(i) + ";\n";
    }
    src += "layout(set = 2, binding = 0) uniform sampler s0;\n";
    src += "layout(set = 3, binding = 0, rgba8) uniform writeonly image2D u0;\n";
    src += "void main() {\n";
    src += "  vec4 v = texture(sampler2D(t" + std::to_string(read_slot) +
           ", s0), vec2(0.5));\n";
    src += "  imageStore(u0, ivec2(gl_GlobalInvocationID.xy), v);\n";
    src += "}\n";
    return src;
}

[[nodiscard]] bool compile(const std::string& glsl, unsigned slots,
                           std::string& msl_out) {
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;  // keep set= / binding= decorations
    gopts.auto_map_bindings = false;
    std::vector<vitreo::u32> spirv;
    if (!compile_glsl_to_spirv(glsl.c_str(), ShaderStage::Compute, gopts,
                               spirv)) {
        return false;
    }
    MslCompileOptions mopts{};
    mopts.argument_buffers = true;
    // Derive the buffer index from the same constant the backend binds at.
    // Hardcoding 1/2/3 here instead cost a debugging round: the shader read
    // [[buffer(1)]] while the backend bound set 1 at index 3, and the dispatch
    // succeeded and sampled nothing. That is precisely the silent failure the
    // shared constant exists to prevent, so the test must not restate it.
    const auto index = [](unsigned set) {
        return BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + set;
    };
    mopts.argument_buffer_sets[1] = {slots, index(1),
                                     MslDescriptorClass::Texture};
    mopts.argument_buffer_sets[2] = {1, index(2), MslDescriptorClass::Sampler};
    mopts.argument_buffer_sets[3] = {1, index(3), MslDescriptorClass::Texture};
    const auto compiled = compile_spirv_to_msl(
        spirv.data(), spirv.size(), ShaderStage::Compute, mopts);
    if (!compiled.valid()) return false;
    msl_out = compiled.msl_text();
    return true;
}

} // namespace

// The layout claim this whole mechanism rests on: slot N lives at byte N * 8,
// and a slot the shader never names still occupies its 8 bytes. Read it off the
// generated MSL: every declared slot must carry its own id, equal to its D3D
// register number.
TEST(DescriptorTableLayout, EverySlotKeepsItsRegisterNumberAsItsArgumentId) {
    constexpr unsigned SLOTS = 32;
    std::string msl;
    ASSERT_TRUE(compile(wide_srv_compute_source(SLOTS, 0), SLOTS, msl));

    if (std::getenv("VITREO_DUMP_MSL") != nullptr) std::fputs(msl.c_str(), stderr);
    // The set-1 argument buffer must arrive as one buffer argument, not 32, at
    // the index the backend binds it.
    const std::string expected_index =
        "[[buffer(" +
        std::to_string(BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 1) + ")]]";
    EXPECT_NE(msl.find(expected_index), std::string::npos) << msl;

    // Slot N at id(N), including the slots the shader never reads -- that is
    // what pad_argument_buffer_resources buys, and what lets the host encode
    // absolute D3D register numbers.
    for (unsigned slot = 0; slot < SLOTS; ++slot) {
        const std::string id = "[[id(" + std::to_string(slot) + ")]]";
        EXPECT_NE(msl.find(id), std::string::npos)
            << "slot " << slot << " has no argument id\n" << msl;
    }

    // And the flat texture namespace must be empty for this set: if SPIRV-Cross
    // fell back to discrete bindings we would see [[texture(n)]] instead, and
    // slots past Metal's limit would silently bind nothing.
    EXPECT_EQ(msl.find("[[texture("), std::string::npos)
        << "set 1 fell back to discrete texture bindings\n" << msl;
}


namespace {

/// A 1x1 R8 texture holding `value`, readable by a shader.
[[nodiscard]] std::unique_ptr<BackendTexture2D> value_texture(
    GraphicsBackendDevice& device, std::uint8_t value) {
    BackendTexture2DDesc td{};
    td.width = td.height = 1;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::R8Unorm;
    td.shader_resource = true;
    auto texture = device.create_texture_2d(td, &value, 1);
    return texture;
}

[[nodiscard]] BackendTextureViewDesc whole_texture_view() {
    BackendTextureViewDesc view{};
    view.dimension = BackendTextureViewDimension::Texture2D;
    view.mip_levels = 1;
    view.array_size = 1;
    return view;
}

} // namespace

// The test that justifies the mechanism. Slot 20 is past every flat limit this
// backend has (8 texture slots, 4 constant buffers), so a shader reading it
// through the flat path binds nothing and samples black.
//
// A decoy sits at slot 3. If the host and the shader disagreed about where slot
// 20 lives -- an off-by-one in the id mapping, packing that skipped the
// undeclared slots, a wrong byte stride -- the shader would read the decoy or an
// empty slot, and the dispatch would still succeed. Reading the right value is
// the only evidence that the layout is right.
TEST(DescriptorTable, ShaderReadsSlotsBeyondTheFlatTextureLimit) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) {
        GTEST_SKIP() << "no Tier-2 argument buffers";
    }

    constexpr unsigned SLOTS = 32;
    constexpr unsigned READ_SLOT = 20;
    constexpr unsigned DECOY_SLOT = 3;
    static_assert(READ_SLOT >= BACKEND_MAX_TEXTURE_SLOTS,
                  "the point is to read past the flat limit");

    std::string msl;
    ASSERT_TRUE(compile(wide_srv_compute_source(SLOTS, READ_SLOT), SLOTS, msl))
        << "shader compilation";

    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = "main0";
    pd.compute_shader_msl = msl;
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_NE(pipeline, nullptr);
    ASSERT_TRUE(pipeline->valid()) << msl;

    // 0xCC at the slot the shader reads, 0x11 at the decoy.
    auto wanted = value_texture(device, 0xCC);
    auto decoy = value_texture(device, 0x11);
    ASSERT_NE(wanted, nullptr);
    ASSERT_NE(decoy, nullptr);

    BackendTexture2DDesc od{};
    od.width = od.height = 1;
    od.mip_levels = od.array_size = 1;
    od.pixel_format = PixelFormat::RGBA8Unorm;
    od.unordered_access = true;
    od.render_target = true;
    auto output = device.create_texture_2d(od, nullptr, 0);
    ASSERT_NE(output, nullptr);
    ASSERT_TRUE(output->clear_render_target({0.0f, 0.0f, 0.0f, 1.0f}));

    auto srvs = device.create_descriptor_table(
        {SLOTS, BackendDescriptorClass::Texture});
    auto samplers = device.create_descriptor_table(
        {1, BackendDescriptorClass::Sampler});
    auto uavs = device.create_descriptor_table(
        {1, BackendDescriptorClass::Texture});
    ASSERT_NE(srvs, nullptr);
    ASSERT_NE(samplers, nullptr);
    ASSERT_NE(uavs, nullptr);
    EXPECT_EQ(srvs->slot_count(), SLOTS);

    const auto view = whole_texture_view();
    ASSERT_TRUE(srvs->set_texture(READ_SLOT, wanted.get(), view));
    ASSERT_TRUE(srvs->set_texture(DECOY_SLOT, decoy.get(), view));
    ASSERT_TRUE(uavs->set_texture(0, output.get(), view));

    BackendSamplerDesc sampler{};
    sampler.min_filter = BackendFilter::Nearest;
    sampler.mag_filter = BackendFilter::Nearest;
    sampler.mipmaps_enabled = false;
    sampler.address_u = BackendAddressMode::Clamp;
    sampler.address_v = BackendAddressMode::Clamp;
    ASSERT_TRUE(samplers->set_sampler(0, sampler));

    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = call.group_count_y = call.group_count_z = 1;
    call.threads_per_group_x = 1;
    call.threads_per_group_y = 1;
    call.threads_per_group_z = 1;
    // Tables only: the no-mixing rule means nothing goes in the flat arrays.
    call.descriptor_tables[1] = srvs.get();
    call.descriptor_tables[2] = samplers.get();
    call.descriptor_tables[3] = uavs.get();
    ASSERT_TRUE(device.dispatch(call));

    std::array<std::uint8_t, 4> pixel{};
    // Row pitch is in BYTES: one RGBA8 pixel is four.
    ASSERT_TRUE(output->readback(0, pixel.data(), 4));
    EXPECT_NEAR(pixel[0], 0xCC, 1)
        << "read slot " << READ_SLOT << " but got "
        << static_cast<unsigned>(pixel[0]) << " (decoy at slot " << DECOY_SLOT
        << " holds 0x11)";
}

// A typed buffer view (D3D Buffer<T>) in a table slot is read through its own
// element window and format, exactly as a flat binding reads it. The slot used
// to be left empty -- every table-mode shader read zeros from Buffer<T> -- so a
// decoy view at slot 1 and a FirstElement window at slot 9 pin both the slot
// and the window.
TEST(DescriptorTable, TypedBufferSlotsReadTheirOwnViewWindow) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) {
        GTEST_SKIP() << "no Tier-2 argument buffers";
    }
    constexpr unsigned SLOTS = 16;
    constexpr unsigned READ_SLOT = 9;
    constexpr unsigned DECOY_SLOT = 1;
    constexpr unsigned FIRST = 4;
    constexpr unsigned COUNT = 8;
    constexpr unsigned WORDS = 64;

    std::string glsl = "#version 450\nlayout(local_size_x = 1) in;\n";
    for (unsigned i = 0; i < SLOTS; ++i) {
        glsl += "layout(set = 1, binding = " + std::to_string(i) +
                ") uniform utextureBuffer t" + std::to_string(i) + ";\n";
    }
    glsl += "layout(set = 3, binding = 0, r32ui) uniform writeonly uimage2D u0;\n";
    glsl += "void main() {\n  int i = int(gl_GlobalInvocationID.x);\n";
    glsl += "  imageStore(u0, ivec2(i, 0), uvec4(texelFetch(t" +
            std::to_string(READ_SLOT) + ", i).x));\n}\n";
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    gopts.auto_map_bindings = false;
    std::vector<vitreo::u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(glsl.c_str(), ShaderStage::Compute,
                                      gopts, spirv));
    MslCompileOptions mopts{};
    mopts.argument_buffers = true;
    mopts.argument_buffer_sets[1] = {SLOTS,
                                     BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 1,
                                     MslDescriptorClass::Texture};
    mopts.argument_buffer_sets[3] = {1, BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 3,
                                     MslDescriptorClass::Texture};
    const auto compiled = compile_spirv_to_msl(
        spirv.data(), spirv.size(), ShaderStage::Compute, mopts);
    ASSERT_TRUE(compiled.valid());
    const std::string msl = compiled.msl_text();
    ASSERT_NE(msl.find("texture_buffer"), std::string::npos) << msl;

    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = "main0";
    pd.compute_shader_msl = msl;
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_NE(pipeline, nullptr);
    ASSERT_TRUE(pipeline->valid()) << msl;

    std::vector<vitreo::u32> words(WORDS), decoy_words(WORDS);
    for (unsigned i = 0; i < WORDS; ++i) {
        words[i] = 1000u + i;
        decoy_words[i] = 9000u + i;
    }
    BackendBufferDesc bd{};
    bd.byte_width = WORDS * 4;
    bd.shader_resource = true;
    auto storage = device.create_buffer(bd, words.data());
    auto decoy_storage = device.create_buffer(bd, decoy_words.data());
    ASSERT_TRUE(storage && decoy_storage);
    auto view = device.create_texture_buffer(*storage, PixelFormat::R32Uint,
                                             FIRST, COUNT, false);
    auto decoy = device.create_texture_buffer(*decoy_storage,
                                              PixelFormat::R32Uint, 0, COUNT,
                                              false);
    ASSERT_TRUE(view && view->valid() && decoy && decoy->valid());

    BackendTexture2DDesc od{};
    od.width = COUNT;
    od.height = 1;
    od.mip_levels = od.array_size = 1;
    od.pixel_format = PixelFormat::R32Uint;
    od.unordered_access = true;
    auto output = device.create_texture_2d(od, nullptr, 0);
    ASSERT_NE(output, nullptr);

    auto srvs = device.create_descriptor_table(
        {SLOTS, BackendDescriptorClass::Texture});
    auto uavs = device.create_descriptor_table(
        {1, BackendDescriptorClass::Texture});
    ASSERT_TRUE(srvs && uavs);
    ASSERT_TRUE(srvs->set_texture_buffer(READ_SLOT, view.get()));
    ASSERT_TRUE(srvs->set_texture_buffer(DECOY_SLOT, decoy.get()));
    ASSERT_TRUE(uavs->set_texture(0, output.get(), whole_texture_view()));

    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = COUNT;
    call.group_count_y = call.group_count_z = 1;
    call.threads_per_group_x = call.threads_per_group_y =
        call.threads_per_group_z = 1;
    call.descriptor_tables[1] = srvs.get();
    call.descriptor_tables[3] = uavs.get();
    ASSERT_TRUE(device.dispatch(call));

    std::array<vitreo::u32, COUNT> texels{};
    ASSERT_TRUE(output->readback(0, texels.data(), COUNT * 4));
    for (unsigned i = 0; i < COUNT; ++i) {
        EXPECT_EQ(texels[i], 1000u + FIRST + i) << "texel " << i;
    }

    // Clearing the slot is still allowed and leaves nothing bound.
    ASSERT_TRUE(srvs->set_texture_buffer(READ_SLOT, nullptr));
}

TEST(DescriptorTable, ComputeReadAndWriteAliasesKeepWritableResidency) {
    auto& device = MetalDevice::instance();
    if (!device.available() || !device.supports_descriptor_tables()) GTEST_SKIP();
    for (const bool typed : {false, true}) {
        SCOPED_TRACE(typed);
        BackendComputePipelineDesc pd{};
        pd.compute_entry_point = "main0";
        pd.compute_shader_msl =
            "#include <metal_stdlib>\nusing namespace metal;\nstruct Reads { " +
            std::string(typed ? "texture_buffer<uint> value" : "const device uint* value") +
            " [[id(0)]]; }; struct Writes { device uint* value [[id(0)]]; "
            "device uint* output [[id(1)]]; }; kernel void main0(constant Reads& r [[buffer(" +
            std::to_string(BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 1) +
            ")]], constant Writes& w [[buffer(" +
            std::to_string(BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 3) +
            ")]]) { uint prior = " +
            std::string(typed ? "r.value.read(0u).x" : "r.value[0]") +
            "; w.value[0] = prior + 1u; w.output[0] = prior; }";
        auto pipeline = device.create_compute_pipeline(pd);
        ASSERT_TRUE(pipeline && pipeline->valid()) << pd.compute_shader_msl;
        BackendBufferDesc bd{};
        bd.byte_width = 256;
        bd.shader_resource = bd.unordered_access = true;
        std::array<vitreo::u32, 64> initial{};
        initial[0] = 1;
        auto values = device.create_buffer(bd, initial.data());
        auto output = device.create_buffer(bd, initial.data());
        ASSERT_TRUE(values && output);
        auto srvs = device.create_descriptor_table(
            {1, typed ? BackendDescriptorClass::Texture : BackendDescriptorClass::Buffer});
        auto uavs = device.create_descriptor_table({2, BackendDescriptorClass::Buffer});
        ASSERT_TRUE(srvs && uavs);
        auto view = typed ? device.create_texture_buffer(*values, PixelFormat::R32Uint, 0, 64, false)
                          : nullptr;
        if (typed) ASSERT_TRUE(view && srvs->set_texture_buffer(0, view.get()));
        else ASSERT_TRUE(srvs->set_buffer(0, values.get(), 0));
        ASSERT_TRUE(uavs->set_buffer(0, values.get(), 0));
        ASSERT_TRUE(uavs->set_buffer(1, output.get(), 0));
        BackendDispatchCall call{};
        call.pipeline = pipeline.get();
        call.group_count_x = call.group_count_y = call.group_count_z = 1;
        call.threads_per_group_x = call.threads_per_group_y = call.threads_per_group_z = 1;
        call.descriptor_tables[1] = srvs.get();
        call.descriptor_tables[3] = uavs.get();
        for (vitreo::u32 n = 0; n < 30; ++n) ASSERT_TRUE(device.dispatch(call));
        ASSERT_TRUE(device.wait_idle());
        vitreo::u32 last = 0, prior = 0;
        ASSERT_TRUE(values->read(0, &last, sizeof(last)));
        ASSERT_TRUE(output->read(0, &prior, sizeof(prior)));
        EXPECT_EQ(last, 31u); // thirty increments of the supplied one
        EXPECT_EQ(prior, 30u);
    }
}

// A table is persistent state, not a per-draw payload: a slot keeps its value
// until it is overwritten. That is what lets a frontend mirror D3D's binding
// model, where PSSetShaderResources touches only the range it names.
//
// And a dispatch takes a SNAPSHOT. Rebinding a slot afterwards must not reach
// back and change work already submitted -- which it would if the table handed
// the GPU the buffer it keeps mutating.
TEST(DescriptorTable, RebindingAfterDispatchDoesNotChangeTheSubmittedWork) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) {
        GTEST_SKIP() << "no Tier-2 argument buffers";
    }

    constexpr unsigned SLOTS = 32;
    constexpr unsigned READ_SLOT = 20;
    std::string msl;
    ASSERT_TRUE(compile(wide_srv_compute_source(SLOTS, READ_SLOT), SLOTS, msl));

    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = "main0";
    pd.compute_shader_msl = msl;
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_NE(pipeline, nullptr);

    auto first = value_texture(device, 0x40);
    auto second = value_texture(device, 0xF0);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);

    const auto make_output = [&] {
        BackendTexture2DDesc od{};
        od.width = od.height = 1;
        od.mip_levels = od.array_size = 1;
        od.pixel_format = PixelFormat::RGBA8Unorm;
        od.unordered_access = true;
        return device.create_texture_2d(od, nullptr, 0);
    };

    auto srvs = device.create_descriptor_table(
        {SLOTS, BackendDescriptorClass::Texture});
    auto samplers = device.create_descriptor_table(
        {1, BackendDescriptorClass::Sampler});
    auto uavs = device.create_descriptor_table(
        {1, BackendDescriptorClass::Texture});
    ASSERT_NE(srvs, nullptr);

    BackendSamplerDesc sampler{};
    sampler.mipmaps_enabled = false;
    ASSERT_TRUE(samplers->set_sampler(0, sampler));
    const auto view = whole_texture_view();

    const auto run = [&](BackendTexture2D* source, BackendTexture2D* out) {
        EXPECT_TRUE(srvs->set_texture(READ_SLOT, source, view));
        EXPECT_TRUE(uavs->set_texture(0, out, view));
        BackendDispatchCall call{};
        call.pipeline = pipeline.get();
        call.group_count_x = call.group_count_y = call.group_count_z = 1;
        call.threads_per_group_x = 1;
        call.threads_per_group_y = 1;
        call.threads_per_group_z = 1;
        call.descriptor_tables[1] = srvs.get();
        call.descriptor_tables[2] = samplers.get();
        call.descriptor_tables[3] = uavs.get();
        EXPECT_TRUE(device.dispatch(call));
    };

    auto out_first = make_output();
    auto out_second = make_output();
    ASSERT_NE(out_first, nullptr);
    ASSERT_NE(out_second, nullptr);

    // Two dispatches, the slot rebound between them. Read both back only after
    // both are submitted, so a table that aliased one live buffer would show the
    // second value in the first result.
    run(first.get(), out_first.get());
    run(second.get(), out_second.get());

    std::array<std::uint8_t, 4> a{};
    std::array<std::uint8_t, 4> b{};
    ASSERT_TRUE(out_first->readback(0, a.data(), 4));
    ASSERT_TRUE(out_second->readback(0, b.data(), 4));
    EXPECT_NEAR(a[0], 0x40, 1) << "first dispatch saw the rebound texture";
    EXPECT_NEAR(b[0], 0xF0, 1) << "second dispatch missed the rebind";
}

// Slots the shader never reads, and slots nothing was bound to, are both legal:
// D3D lets a shader declare registers it does not use and lets a caller unbind
// ones it no longer needs. Neither may take the dispatch down.
TEST(DescriptorTable, EmptyAndClearedSlotsAreNotAnError) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) {
        GTEST_SKIP() << "no Tier-2 argument buffers";
    }

    auto table = device.create_descriptor_table(
        {8, BackendDescriptorClass::Texture});
    ASSERT_NE(table, nullptr);

    auto texture = value_texture(device, 0x7F);
    ASSERT_NE(texture, nullptr);
    const auto view = whole_texture_view();

    EXPECT_TRUE(table->set_texture(4, texture.get(), view));
    table->clear_slot(4);
    // A null resource is the documented way to unbind, and must not be refused.
    EXPECT_TRUE(table->set_texture(4, nullptr, view));
    // Out of range is a caller error, and is refused rather than silently
    // writing past the table.
    EXPECT_FALSE(table->set_texture(8, texture.get(), view));
    EXPECT_FALSE(table->set_buffer(99, nullptr, 0));
}

// A fragment shader whose t# space is one past the flat texture capacity is
// the shape that takes the descriptor-table path. Constant buffers, textures,
// and samplers each occupy their own set, which is how the DXBC translator
// assigns D3D register spaces.
TEST(DescriptorTableLayout, FragmentShaderPastFlatTextureCapacityCompiles) {
    std::string src = "#version 450\nlayout(location=0) out vec4 o;\n";
    src += "layout(set=0, binding=0) uniform B0 { vec4 a; };\n";
    src += "layout(set=0, binding=1) uniform B1 { vec4 b; };\n";
    for (unsigned i = 0; i < 9; ++i) {
        src += "layout(set=1, binding=" + std::to_string(i) +
               ") uniform texture2D t" + std::to_string(i) + ";\n";
    }
    for (unsigned i = 0; i < 3; ++i) {
        src += "layout(set=2, binding=" + std::to_string(i) +
               ") uniform sampler s" + std::to_string(i) + ";\n";
    }
    src += "void main() {\n";
    src += "  o = texture(sampler2D(t8, s2), vec2(0.5)) + a + b;\n}\n";

    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    gopts.auto_map_bindings = false;
    std::vector<vitreo::u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(src.c_str(), ShaderStage::Fragment, gopts,
                                      spirv));
    MslCompileOptions mopts{};
    mopts.argument_buffers = true;
    const auto index = [](unsigned set) {
        return BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + set;
    };
    mopts.argument_buffer_sets[0] = {2, index(0), MslDescriptorClass::Buffer};
    mopts.argument_buffer_sets[1] = {9, index(1), MslDescriptorClass::Texture};
    mopts.argument_buffer_sets[2] = {3, index(2), MslDescriptorClass::Sampler};
    const auto compiled = compile_spirv_to_msl(
        spirv.data(), spirv.size(), ShaderStage::Fragment, mopts);
    ASSERT_TRUE(compiled.valid()) << "fragment descriptor table failed to compile";
}

// A caller that under-counts the table (buffer SRVs omitted from the high
// water) used to abort inside argument-buffer padding. The compiler grows the
// table to the highest binding the SPIR-V actually declares.
TEST(DescriptorTableLayout, DeclaredBindingPastSlotCountStillCompiles) {
    const char* src = R"(#version 450
layout(location=0) out vec4 o;
layout(set=1, binding=0) uniform texture2D t0;
layout(set=1, binding=6) uniform texture2D t6;
layout(set=2, binding=0) uniform sampler s0;
void main() { o = texture(sampler2D(t6, s0), vec2(0.5)); }
)";
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    gopts.auto_map_bindings = false;
    std::vector<vitreo::u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(src, ShaderStage::Fragment, gopts, spirv));
    MslCompileOptions mopts{};
    mopts.argument_buffers = true;
    const auto index = [](unsigned set) {
        return BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + set;
    };
    mopts.argument_buffer_sets[1] = {2, index(1), MslDescriptorClass::Texture};
    mopts.argument_buffer_sets[2] = {1, index(2), MslDescriptorClass::Sampler};
    const auto compiled = compile_spirv_to_msl(
        spirv.data(), spirv.size(), ShaderStage::Fragment, mopts);
    ASSERT_TRUE(compiled.valid());
    EXPECT_NE(std::string(compiled.msl_text()).find("[[id(6)]]"),
              std::string::npos);
}

// Apple Metal Feature Set Tables: Write is independent of read_write support.
// Start with nonzero bits, then require a compute store to produce zero in
// every component. Zero has an all-zero encoding in each listed format.
TEST(DescriptorTable, StoreOnlyFormatsWriteThroughFlatAndTableBindings) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const PixelFormat formats[] = {
        PixelFormat::A8Unorm, PixelFormat::R8Snorm,
        PixelFormat::R16Unorm, PixelFormat::R16Snorm,
        PixelFormat::RG8Unorm, PixelFormat::RG8Snorm,
        PixelFormat::RG8Uint, PixelFormat::RG8Sint,
        PixelFormat::RG16Unorm, PixelFormat::RG16Snorm,
        PixelFormat::RG16Float, PixelFormat::RG16Uint, PixelFormat::RG16Sint,
        PixelFormat::RG32Float, PixelFormat::RG32Uint, PixelFormat::RG32Sint,
        PixelFormat::RGBA8Snorm, PixelFormat::RGBA16Unorm,
        PixelFormat::RGBA16Snorm, PixelFormat::RGB10A2Unorm,
        PixelFormat::RGB10A2Uint, PixelFormat::RG11B10Float,
    };
    for (const auto format : formats) {
        SCOPED_TRACE(static_cast<unsigned>(format));
        const auto info = format_table(format);
        const bool uint_format = format == PixelFormat::RG8Uint ||
            format == PixelFormat::RG16Uint || format == PixelFormat::RG32Uint ||
            format == PixelFormat::RGB10A2Uint;
        const bool sint_format = format == PixelFormat::RG8Sint ||
            format == PixelFormat::RG16Sint || format == PixelFormat::RG32Sint;
        const std::string type = uint_format ? "uint" : sint_format ? "int" : "float";
        for (bool table_mode : {false, true}) {
            SCOPED_TRACE(table_mode);
            if (table_mode && !device.supports_descriptor_tables()) continue;
            std::string msl = "#include <metal_stdlib>\nusing namespace metal;\n";
            if (table_mode) {
                msl += "struct Outputs { texture2d<" + type +
                    ", access::write> output [[id(0)]]; };\n";
                msl += "kernel void main0(constant Outputs& outputs [[buffer(" +
                    std::to_string(BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 3) +
                    ")]]) { outputs.output.write(" + type + "4(0), uint2(0)); }";
            } else {
                msl += "kernel void main0(texture2d<" + type +
                    ", access::write> output [[texture(8)]]) { output.write(" +
                    type + "4(0), uint2(0)); }";
            }
            BackendComputePipelineDesc pd{};
            pd.compute_entry_point = "main0";
            pd.compute_shader_msl = msl;
            auto pipeline = device.create_compute_pipeline(pd);
            ASSERT_NE(pipeline, nullptr);
            ASSERT_TRUE(pipeline->valid()) << msl;
            BackendTexture2DDesc td{};
            td.width = td.height = td.mip_levels = td.array_size = 1;
            td.pixel_format = format;
            td.unordered_access = true;
            std::array<std::uint8_t, 16> bytes{};
            bytes.fill(0x55);
            auto texture = device.create_texture_2d(td, bytes.data(), info.bytes_per_pixel);
            ASSERT_NE(texture, nullptr);
            BackendDispatchCall call{};
            call.pipeline = pipeline.get();
            call.group_count_x = call.group_count_y = call.group_count_z = 1;
            std::unique_ptr<BackendDescriptorTable> table;
            if (table_mode) {
                table = device.create_descriptor_table({1, BackendDescriptorClass::Texture});
                ASSERT_NE(table, nullptr);
                ASSERT_TRUE(table->set_texture(0, texture.get(), whole_texture_view()));
                call.descriptor_tables[3] = table.get();
            } else {
                call.textures[8] = texture.get();
                call.texture_views[8] = whole_texture_view();
            }
            ASSERT_TRUE(device.dispatch(call));
            ASSERT_TRUE(texture->readback(0, bytes.data(), info.bytes_per_pixel));
            for (unsigned i = 0; i < info.bytes_per_pixel; ++i) EXPECT_EQ(bytes[i], 0);
        }
    }
}

// A Vulkan descriptor set is one argument buffer whose ids the host chooses
// (MslVulkanSet): bindings in ascending order, each a dense run of ids, a
// combined image sampler a texture run then a sampler run, and one id holding
// the address of the set's buffer-size array. A shader that declares only some
// bindings must still read every other binding at the host's ids, and a
// runtime array's length must come from the bound range in that array.
TEST(DescriptorTable, VulkanSetLayoutIdsAndBufferSizesAreTheHostContract) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    constexpr auto source = R"(
#version 450
layout(local_size_x = 1) in;
layout(std140, set = 0, binding = 0) uniform Params { uvec4 value; } params;
layout(set = 0, binding = 2) uniform sampler2D combined;
layout(set = 0, binding = 4) uniform texture2D separate;
layout(set = 0, binding = 5) uniform sampler point_sampler;
layout(std430, set = 0, binding = 7) buffer Out { uint words[]; } results;
void main() {
    results.words[0] = params.value.x;
    results.words[1] = uint(texelFetch(combined, ivec2(0), 0).r * 255.0 + 0.5);
    results.words[2] = uint(texture(sampler2D(separate, point_sampler), vec2(0.5)).r * 255.0 + 0.5);
    results.words[3] = uint(results.words.length());
}
)";
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<vitreo::u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(source, ShaderStage::Compute, gopts, spirv));

    // Layout: b0 UBO x1 -> id 0; b1 SSBO x2 (unused by the shader) -> 1..2;
    // b2 combined x1 -> texture 3, sampler 4; b4 texture x1 -> 5;
    // b5 sampler x1 -> 6; b7 SSBO x1 -> 7; sizes -> 8.
    MslCompileOptions mopts{};
    mopts.argument_buffers = true;
    auto& set = mopts.vulkan_sets[0];
    set.active = true;
    set.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 0;
    set.slot_count = 9;
    set.buffer_size_slot = 8;
    set.bindings = {
        {0, 1, MslVulkanBindingKind::Buffer, 0, 0},
        {1, 2, MslVulkanBindingKind::Buffer, 1, 0},
        {2, 1, MslVulkanBindingKind::SampledImage, 3, 4},
        {4, 1, MslVulkanBindingKind::Texture, 5, 0},
        {5, 1, MslVulkanBindingKind::Sampler, 6, 0},
        {7, 1, MslVulkanBindingKind::Buffer, 7, 0},
    };
    std::string entry;
    const auto shader = compile_spirv_to_msl(spirv.data(), spirv.size(), ShaderStage::Compute, mopts, "main", &entry);
    ASSERT_TRUE(shader.valid()) << shader.failure;
    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = entry;
    pd.compute_shader_msl = shader.msl_text();
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid()) << shader.msl_text();

    const auto constant = [&](vitreo::usize bytes, const void* data) {
        BackendBufferDesc desc{};
        desc.byte_width = bytes;
        desc.constant_buffer = true;
        return device.create_buffer(desc, data);
    };
    const std::array<vitreo::u32, 4> param_words{0xBEEF, 0, 0, 0};
    auto params = constant(sizeof(param_words), param_words.data());
    BackendHeapDesc heap_desc{};
    heap_desc.size = 4096;
    heap_desc.cpu_visible = heap_desc.buffers_only = true;
    auto out = device.create_heap(heap_desc);
    ASSERT_TRUE(params && out);
    std::memset(out->host_pointer(), 0, 64);
    auto combined = value_texture(device, 0x40);
    auto separate = value_texture(device, 0x90);
    auto decoy = value_texture(device, 0x11);
    ASSERT_TRUE(combined && separate && decoy);
    std::array<vitreo::u32, 9> sizes{};
    sizes[0] = 16;
    sizes[7] = 12;  // the bound range: three words
    auto size_buffer = constant(sizeof(sizes), sizes.data());
    ASSERT_TRUE(size_buffer);

    auto table = device.create_descriptor_table({9, BackendDescriptorClass::Buffer});
    ASSERT_NE(table, nullptr);
    BackendSamplerDesc point{};
    point.min_filter = point.mag_filter = BackendFilter::Nearest;
    point.mipmaps_enabled = false;
    ASSERT_TRUE(table->set_buffer(0, params.get(), 0));
    ASSERT_TRUE(table->set_texture(3, combined.get(), whole_texture_view()));
    ASSERT_TRUE(table->set_sampler(4, point));
    ASSERT_TRUE(table->set_texture(5, separate.get(), whole_texture_view()));
    ASSERT_TRUE(table->set_sampler(6, point));
    ASSERT_TRUE(table->set_buffer(7, out->buffer(), 0));
    ASSERT_TRUE(table->set_buffer(8, size_buffer.get(), 0));
    // A decoy where a D3D-style "binding = id" layout would look.
    ASSERT_TRUE(table->set_texture(2, decoy.get(), whole_texture_view()));

    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = call.group_count_y = call.group_count_z = 1;
    call.descriptor_tables[0] = table.get();
    ASSERT_TRUE(device.dispatch(call));
    ASSERT_TRUE(device.wait_idle());
    std::array<vitreo::u32, 4> words{};
    std::memcpy(words.data(), out->host_pointer(), sizeof(words));
    EXPECT_EQ(words[0], 0xBEEFu);
    EXPECT_EQ(words[1], 0x40u);
    EXPECT_EQ(words[2], 0x90u);
    EXPECT_EQ(words[3], 3u);
}

// A Vulkan pipeline layout may hold a set with no bindings (vkCreateDescriptorSetLayout
// with bindingCount 0) next to the sets the shader uses; the layout's sets and
// sparse binding numbers translate as the host encodes them.
TEST(DescriptorTable, VulkanLayoutWithAnEmptySetTranslates) {
    constexpr auto source = R"(
#version 450
layout(local_size_x = 1) in;
layout(std140, set = 1, binding = 30) uniform Params { uvec4 value; } params;
layout(set = 1, binding = 32) uniform sampler point_sampler;
layout(set = 1, binding = 64) uniform texture2D image;
layout(set = 1, binding = 68, r32ui) uniform uimageBuffer words;
void main() {
    vec4 c = textureLod(sampler2D(image, point_sampler), vec2(0.5), 0.0);
    imageStore(words, 0, uvec4(params.value.x + uint(c.r)));
}
)";
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<vitreo::u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(source, ShaderStage::Compute, gopts, spirv));
    MslCompileOptions mopts{};
    mopts.argument_buffers = true;
    auto& empty = mopts.vulkan_sets[0];
    empty.active = true;
    empty.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 0;
    empty.slot_count = 1;
    empty.buffer_size_slot = 0;
    auto& used = mopts.vulkan_sets[1];
    used.active = true;
    used.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 1;
    used.slot_count = 5;
    used.buffer_size_slot = 4;
    used.bindings = {
        {30, 1, MslVulkanBindingKind::Buffer, 0, 0},
        {32, 1, MslVulkanBindingKind::Sampler, 1, 0},
        {64, 1, MslVulkanBindingKind::Texture, 2, 0},
        {68, 1, MslVulkanBindingKind::Texture, 3, 0},
    };
    std::string entry;
    const auto shader = compile_spirv_to_msl(spirv.data(), spirv.size(), ShaderStage::Compute, mopts, "main", &entry);
    ASSERT_TRUE(shader.valid()) << shader.failure;
}


// Image and texel-buffer atomics (SPIR-V OpImageTexelPointer) are native in
// MSL 3.1, which Vulkan pipelines use for such shaders: SPIRV-Cross's
// emulation below 3.1 needs a companion buffer per image that a Vulkan set
// layout has no slot for. The MSL builds a Metal compute pipeline.
TEST(DescriptorTable, VulkanImageAtomicsTranslateNativelyAtMsl31) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    constexpr auto source = R"(
#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 0, r32ui) uniform uimageBuffer counters;
layout(set = 0, binding = 1, r32ui) uniform uimage2D grid;
void main() {
    imageAtomicAdd(counters, 0, 1u);
    imageAtomicMax(grid, ivec2(0, 0), 7u);
}
)";
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<vitreo::u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(source, ShaderStage::Compute, gopts, spirv));
    MslCompileOptions mopts{};
    mopts.argument_buffers = true;
    auto& set = mopts.vulkan_sets[0];
    set.active = true;
    set.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 0;
    set.slot_count = 3;
    set.buffer_size_slot = 2;
    set.bindings = {
        {0, 1, MslVulkanBindingKind::Texture, 0, 0},
        {1, 1, MslVulkanBindingKind::Texture, 1, 0},
    };
    std::string entry;
    // Below 3.1 the emulation has nowhere to put its buffers.
    EXPECT_FALSE(compile_spirv_to_msl(spirv.data(), spirv.size(), ShaderStage::Compute, mopts, "main", &entry).valid());
    mopts.msl_version = 30100;
    const auto shader = compile_spirv_to_msl(spirv.data(), spirv.size(), ShaderStage::Compute, mopts, "main", &entry);
    ASSERT_TRUE(shader.valid()) << shader.failure;
    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = entry;
    pd.compute_shader_msl = shader.msl_text();
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid()) << shader.msl_text();
}


// An atomic on one component of a packed vector in a storage buffer (scalar
// block layout, as DXC lays out SSBOs: packed_int3 members) must not take the
// address of a vector element, which MSL rejects; it goes through a scalar
// pointer (third_party/patches/spirv-cross-packed-vector-scalar-access.patch).
TEST(DescriptorTable, VulkanAtomicOnAPackedVectorComponentCompiles) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    constexpr auto source = R"(
#version 450
#extension GL_EXT_scalar_block_layout : require
layout(local_size_x = 1) in;
layout(scalar, set = 0, binding = 0) buffer Bounds { ivec3 lo[]; } bounds;
void main() {
    atomicMin(bounds.lo[gl_GlobalInvocationID.x].x, -1);
    atomicMax(bounds.lo[gl_GlobalInvocationID.x].z, 9);
}
)";
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<vitreo::u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(source, ShaderStage::Compute, gopts, spirv));
    MslCompileOptions mopts{};
    mopts.argument_buffers = true;
    auto& set = mopts.vulkan_sets[0];
    set.active = true;
    set.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 0;
    set.slot_count = 2;
    set.buffer_size_slot = 1;
    set.bindings = {{0, 1, MslVulkanBindingKind::Buffer, 0, 0}};
    std::string entry;
    const auto shader = compile_spirv_to_msl(spirv.data(), spirv.size(), ShaderStage::Compute, mopts, "main", &entry);
    ASSERT_TRUE(shader.valid()) << shader.failure;
    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = entry;
    pd.compute_shader_msl = shader.msl_text();
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid()) << shader.msl_text();
}

// Vulkan "Dual-Source Blending": SRC1 factors with a fragment shader that
// writes no Location 0 / Index 1 output is a valid pipeline (the second source
// is undefined). Metal refuses such a pipeline unless the fragment function
// has a [[color(0), index(1)]] output.
TEST(DescriptorTable, VulkanDualSourceBlendWithoutASecondOutputBuildsAPipeline) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<vitreo::u32> vs, fs;
    ASSERT_TRUE(compile_glsl_to_spirv(R"(
#version 450
void main() { gl_Position = vec4(0.0, 0.0, 0.0, 1.0); }
)", ShaderStage::Vertex, gopts, vs));
    ASSERT_TRUE(compile_glsl_to_spirv(R"(
#version 450
layout(location = 0) out vec4 colour;
void main() { colour = vec4(1.0, 0.5, 0.25, 1.0); }
)", ShaderStage::Fragment, gopts, fs));

    const auto second = apply_second_blend_source(fs);
    ASSERT_TRUE(second.valid()) << second.failure;
    // A shader that already writes the second source is left unchanged.
    const auto again = apply_second_blend_source(second.words);
    ASSERT_TRUE(again.valid()) << again.failure;
    EXPECT_EQ(again.words, second.words);

    MslCompileOptions mopts{};
    BackendPipelineDesc pd{};
    const auto vertex = compile_spirv_to_msl(vs.data(), vs.size(), ShaderStage::Vertex, mopts, "main",
                                             &pd.vertex_entry_point);
    ASSERT_TRUE(vertex.valid()) << vertex.failure;
    const auto fragment = compile_spirv_to_msl(second.words.data(), second.words.size(), ShaderStage::Fragment,
                                               mopts, "main", &pd.fragment_entry_point);
    ASSERT_TRUE(fragment.valid()) << fragment.failure;
    EXPECT_NE(std::string(fragment.msl_text()).find("index(1)"), std::string::npos) << fragment.msl_text();
    pd.vertex_shader_msl = vertex.msl_text();
    pd.fragment_shader_msl = fragment.msl_text();
    pd.color_formats[0] = PixelFormat::BGRA8Unorm;
    pd.color_format = pd.color_formats[0];
    pd.independent_blend_enabled = true;
    pd.blend_enabled = true;
    pd.blend_enabled_targets[0] = true;
    pd.source_blend = pd.source_blends[0] = BackendBlendFactor::Source1Alpha;
    pd.destination_blend = pd.destination_blends[0] = BackendBlendFactor::OneMinusSource1Color;
    pd.source_blend_alpha = pd.source_blends_alpha[0] = BackendBlendFactor::One;
    pd.destination_blend_alpha = pd.destination_blends_alpha[0] = BackendBlendFactor::Zero;
    pd.synchronous_compile = true;
    auto pipeline = device.create_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid()) << last_pipeline_failure() << "\n" << pd.fragment_shader_msl;
}

// Vulkan cull distances (shaderCullDistance) on Metal, which has none: the
// vertex shader's CullDistance output becomes per-index culled flags at
// Locations past the interface, and the fragment shader discards on them.
TEST(DescriptorTable, VulkanCullDistancesBecomeFlagsAndADiscard) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<vitreo::u32> vs, fs;
    // The gl_PerVertex block form glslang uses; a vec4 copied
    // through an access chain into the array.
    ASSERT_TRUE(compile_glsl_to_spirv(R"(
#version 450
layout(location = 0) out vec2 uv;
out gl_PerVertex { vec4 gl_Position; float gl_CullDistance[4]; };
void main() {
    vec4 p = vec4(float(gl_VertexIndex & 1), float(gl_VertexIndex >> 1), 0.0, 1.0);
    gl_Position = p;
    uv = p.xy;
    vec4 d = p * 2.0;
    gl_CullDistance[0] = d.x; gl_CullDistance[1] = d.y; gl_CullDistance[2] = d.z; gl_CullDistance[3] = d.w;
}
)", ShaderStage::Vertex, gopts, vs));
    ASSERT_TRUE(compile_glsl_to_spirv(R"(
#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;
void main() { colour = vec4(uv, 0.0, 1.0); }
)", ShaderStage::Fragment, gopts, fs));

    EXPECT_EQ(cull_distance_count(vs), 4u);
    EXPECT_EQ(cull_distance_count(fs), 0u);
    const vitreo::u32 location = std::max(interface_location_end(vs, true), interface_location_end(fs, false));
    EXPECT_EQ(location, 1u);
    const auto culled_vs = apply_cull_distance_vertex(vs, location);
    ASSERT_TRUE(culled_vs.valid()) << culled_vs.failure;
    EXPECT_EQ(cull_distance_count(culled_vs.words), 0u) << "the CullDistance output is removed";
    EXPECT_EQ(interface_location_end(culled_vs.words, true), location + 4);
    const auto culled_fs = apply_cull_distance_fragment(fs, location, 4);
    ASSERT_TRUE(culled_fs.valid()) << culled_fs.failure;

    MslCompileOptions mopts{};
    BackendPipelineDesc pd{};
    const auto vertex = compile_spirv_to_msl(culled_vs.words.data(), culled_vs.words.size(), ShaderStage::Vertex,
                                             mopts, "main", &pd.vertex_entry_point);
    ASSERT_TRUE(vertex.valid()) << vertex.failure;
    const std::string vertex_msl = vertex.msl_text();
    EXPECT_EQ(vertex_msl.find("gl_CullDistance"), std::string::npos) << vertex_msl;
    EXPECT_NE(vertex_msl.find("user(locn4)"), std::string::npos) << vertex_msl;
    const auto fragment = compile_spirv_to_msl(culled_fs.words.data(), culled_fs.words.size(), ShaderStage::Fragment,
                                               mopts, "main", &pd.fragment_entry_point);
    ASSERT_TRUE(fragment.valid()) << fragment.failure;
    const std::string fragment_msl = fragment.msl_text();
    EXPECT_NE(fragment_msl.find("discard_fragment"), std::string::npos) << fragment_msl;
    EXPECT_NE(fragment_msl.find("center_no_perspective"), std::string::npos) << fragment_msl;

    pd.vertex_shader_msl = vertex_msl;
    pd.fragment_shader_msl = fragment_msl;
    pd.color_formats[0] = PixelFormat::BGRA8Unorm;
    pd.color_format = pd.color_formats[0];
    pd.synchronous_compile = true;
    auto pipeline = device.create_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid()) << last_pipeline_failure() << "\n" << vertex_msl << fragment_msl;
}

// The standalone-array form of the output, and a module with no cull
// distances, which both passes leave unchanged.
TEST(DescriptorTable, VulkanCullDistancePassesLeaveOtherShadersAlone) {
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<vitreo::u32> vs;
    ASSERT_TRUE(compile_glsl_to_spirv(R"(
#version 450
layout(location = 2) in vec4 p;
layout(location = 3) out vec4 a[2];
void main() { gl_Position = p; a[0] = p; a[1] = p; }
)", ShaderStage::Vertex, gopts, vs));
    EXPECT_EQ(cull_distance_count(vs), 0u);
    EXPECT_EQ(interface_location_end(vs, true), 5u) << "an array output takes a Location per element";
    const auto same = apply_cull_distance_vertex(vs, 5);
    ASSERT_TRUE(same.valid()) << same.failure;
    EXPECT_EQ(same.words, vs);
}

// The cull-distance contract on the GPU: a triangle whose every vertex has a
// negative CullDistance[0] produces no fragments; one with mixed signs draws.
TEST(DescriptorTable, VulkanCullDistanceCullsOnlyAllNegativePrimitives) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<vitreo::u32> vs, fs;
    ASSERT_TRUE(compile_glsl_to_spirv(R"(
#version 450
out gl_PerVertex { vec4 gl_Position; float gl_CullDistance[1]; };
const vec2 corner[6] = vec2[](vec2(-1.0, -1.0), vec2(0.0, -1.0), vec2(-1.0, 3.0),
                              vec2(0.0, -1.0), vec2(1.0, -1.0), vec2(1.0, 3.0));
void main() {
    gl_Position = vec4(corner[gl_VertexIndex], 0.0, 1.0);
    // Left triangle: all three negative. Right triangle: one negative.
    gl_CullDistance[0] = gl_VertexIndex <= 3 ? -1.0 : 1.0;
}
)", ShaderStage::Vertex, gopts, vs));
    ASSERT_TRUE(compile_glsl_to_spirv(R"(
#version 450
layout(location = 0) out vec4 colour;
void main() { colour = vec4(1.0); }
)", ShaderStage::Fragment, gopts, fs));
    const vitreo::u32 location = std::max(interface_location_end(vs, true), interface_location_end(fs, false));
    const auto culled_vs = apply_cull_distance_vertex(vs, location);
    ASSERT_TRUE(culled_vs.valid()) << culled_vs.failure;
    const auto culled_fs = apply_cull_distance_fragment(fs, location, cull_distance_count(vs));
    ASSERT_TRUE(culled_fs.valid()) << culled_fs.failure;

    MslCompileOptions mopts{};
    BackendPipelineDesc pd{};
    const auto vertex = compile_spirv_to_msl(culled_vs.words.data(), culled_vs.words.size(), ShaderStage::Vertex,
                                             mopts, "main", &pd.vertex_entry_point);
    ASSERT_TRUE(vertex.valid()) << vertex.failure;
    const auto fragment = compile_spirv_to_msl(culled_fs.words.data(), culled_fs.words.size(), ShaderStage::Fragment,
                                               mopts, "main", &pd.fragment_entry_point);
    ASSERT_TRUE(fragment.valid()) << fragment.failure;
    pd.vertex_shader_msl = vertex.msl_text();
    pd.fragment_shader_msl = fragment.msl_text();
    pd.color_formats[0] = PixelFormat::RGBA8Unorm;
    pd.color_format = pd.color_formats[0];
    pd.synchronous_compile = true;
    auto pipeline = device.create_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid()) << last_pipeline_failure();

    BackendTexture2DDesc td{};
    td.width = 2;
    td.height = 1;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::RGBA8Unorm;
    td.render_target = true;
    td.shader_resource = true;
    const std::array<vitreo::u8, 8> cleared{};
    auto target = device.create_texture_2d(td, cleared.data(), 8);
    ASSERT_TRUE(target);
    BackendRenderPassDesc pass_desc{};
    pass_desc.color_targets[0] = target.get();
    pass_desc.color_formats[0] = PixelFormat::RGBA8Unorm;
    pass_desc.preserve_color_contents = true;
    auto pass = device.create_render_pass_standalone(pass_desc);
    ASSERT_TRUE(pass && pass->valid());
    BackendDrawCall call{};
    call.pipeline = pipeline.get();
    call.topology = BackendPrimitiveTopology::TriangleList;
    call.vertex_count = 6;
    call.instance_count = 1;
    call.viewport = {0, 0, 2, 1, 0, 1};
    ASSERT_TRUE(pass->draw(call) && pass->end());
    std::array<vitreo::u8, 8> pixels{};
    ASSERT_TRUE(target->readback_slice(0, 0, pixels.data(), 8));
    EXPECT_EQ((std::array<vitreo::u8, 4>{pixels[0], pixels[1], pixels[2], pixels[3]}),
              (std::array<vitreo::u8, 4>{0, 0, 0, 0}))
        << "the all-negative triangle is culled";
    EXPECT_EQ((std::array<vitreo::u8, 4>{pixels[4], pixels[5], pixels[6], pixels[7]}),
              (std::array<vitreo::u8, 4>{255, 255, 255, 255}))
        << "the mixed triangle is drawn";
}
