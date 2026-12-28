// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_sm51_gpu.cpp
/// @brief Shader model 5.1 descriptor arrays on a real GPU: every corpus blob
/// compiles to Metal through the descriptor-table (argument-buffer) path,
/// and the execution shader, dispatched through the backend's descriptor
/// tables, writes exactly what WARP12 wrote.
///
/// Blobs: tools/oracle_probe/d3d12_sm51/ (fxc 10.1 on Windows). Expected
/// output: tools/oracle_probe/d3d12_sm51_exec_probe.expected, from
/// d3d12_sm51_exec_probe.c run on WARP12.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/dxbc_parser.hpp"
#include "graphics/shaders/dxbc_to_spirv.hpp"
#include "graphics/shaders/shader_types.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "graphics/shaders/sampler_features.hpp"

#include "../oracle_data/d3d12_heapwin/d3d12_heapwin_shaders.h"
#include "../oracle_data/d3d12_sm51/d3d12_sm51_shaders.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

constexpr u32 kRunSlots = 32;

u32 class_set(DxbcRegisterClass cls) {
    switch (cls) {
    case DxbcRegisterClass::ConstantBuffer: return 0;
    case DxbcRegisterClass::ShaderResource: return 1;
    case DxbcRegisterClass::Sampler: return 2;
    case DxbcRegisterClass::UnorderedAccess: return 3;
    }
    return 0;
}

/// One table per class; each (class, space) gets kRunSlots bindings in space
/// order, the last running to the end of the table.
struct PackedLayout {
    std::vector<DxbcRegisterRemap> remap;
    std::array<u32, MSL_DESCRIPTOR_SET_COUNT> slots{};
};

PackedLayout packed_layout(const DxbcContainer& c) {
    std::map<DxbcRegisterClass, std::set<u32>> spaces;
    for (const auto& d : c.binding_declarations) {
        spaces[d.register_class].insert(d.space);
    }
    PackedLayout layout;
    for (const auto& [cls, list] : spaces) {
        u32 k = 0;
        for (const u32 space : list) {
            const bool last = k + 1 == list.size();
            layout.remap.push_back({cls, space, 0u,
                                    last ? kDxbcUnboundedRange : kRunSlots,
                                    class_set(cls), k * kRunSlots});
            ++k;
        }
        // The last run's unbounded arrays end with the table.
        layout.slots[class_set(cls)] = (k + 1) * kRunSlots;
    }
    return layout;
}

MslCompileOptions table_options(const std::array<u32, 4>& slots) {
    MslCompileOptions m{};
    m.argument_buffers = true;
    const MslDescriptorClass classes[4] = {
        MslDescriptorClass::Buffer, MslDescriptorClass::Texture,
        MslDescriptorClass::Sampler, MslDescriptorClass::Buffer};
    for (u32 set = 0; set < 4; ++set) {
        m.argument_buffer_sets[set] = {
            slots[set], BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + set,
            classes[set]};
    }
    return m;
}

const Sm51Blob* blob_named(const char* name) {
    for (const auto& blob : kSm51Blobs) {
        if (std::string(blob.name) == name) return &blob;
    }
    return nullptr;
}

/// The lines of d3d12_sm51_exec_probe.expected from the header naming
/// @p shader ("d3d12_sm51_exec_probe: <shader> on WARP12") to the next one.
std::vector<std::string> expected_section(const std::string& shader) {
    std::ifstream file(std::string(VITREO_SOURCE_DIR) +
                       "/tests/oracle_data/d3d12_sm51_exec_probe.expected");
    std::vector<std::string> lines;
    bool inside = false;
    for (std::string line; std::getline(file, line);) {
        if (line.rfind("d3d12_sm51_exec_probe: ", 0) == 0) {
            inside = line.find(" " + shader + " ") != std::string::npos;
        }
        if (inside) lines.push_back(line);
    }
    return lines;
}

std::unique_ptr<BackendBuffer> buffer(const void* data, usize bytes, bool uav,
                                      bool cb = false) {
    BackendBufferDesc desc{};
    desc.byte_width = bytes;
    desc.shader_resource = !cb;
    desc.constant_buffer = cb;
    desc.unordered_access = uav;
    return MetalDevice::instance().create_buffer(desc, data);
}

}  // namespace

// Every blob (the ROV one aside: refused) translates with a remap and its
// MSL -- descriptor arrays as argument-buffer arrays, runtime arrays sized
// by their table -- is accepted by the Metal compiler; the vertex and pixel
// shaders as one pipeline, the rest as compute kernels (the geometry, hull
// and domain shaders lowered as the D3D11 frontend lowers them).
TEST(Sm51Gpu, EveryCorpusShaderCompilesToMetal) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) {
        GTEST_SKIP() << "no Tier-2 argument buffers";
    }
    std::string vertex_msl;
    std::vector<std::pair<std::string, std::string>> fragments;
    for (const auto& blob : kSm51Blobs) {
        const std::string name = blob.name;
        const auto c = parse_dxbc(blob.code, blob.size);
        ASSERT_TRUE(c.valid()) << name;
        const PackedLayout layout = packed_layout(c);
        DxbcTranslationOptions options{};
        options.register_remap = layout.remap;
        options.emulate_geometry_with_compute =
            c.stage == ShaderStage::Geometry;
        options.emulate_tessellation =
            c.stage == ShaderStage::Hull || c.stage == ShaderStage::Domain;
        options.domain_to_compute = c.stage == ShaderStage::Domain;
        // ps_rov: an array of RasterizerOrderedTexture2D, ordered by Metal
        // raster order group 0 (the D3D12 frontend's ROVsSupported path).
        options.rasterizer_ordered_views = true;
        const auto spirv = translate_dxbc_to_spirv(c, options);
        ASSERT_TRUE(spirv.valid()) << name << ": " << spirv.failure;
        auto msl_options = table_options(layout.slots);
        for (const auto& binding : spirv.bindings) {
            if (binding.declaration.rasterizer_ordered) {
                msl_options.raster_ordered_bindings.emplace_back(
                    binding.descriptor_set, binding.binding);
            }
        }
        EXPECT_EQ(msl_options.raster_ordered_bindings.empty(), name != "ps_rov")
            << name;
        if (spirv.uses_typed_uav_atomics) {
            // As the frontends raise it (d3d11_pipeline.cpp): an atomic on a
            // storage image -- here an element of an array -- is native from
            // MSL 3.1, and SPIRV-Cross cannot emulate it for an array.
            auto refused = msl_options;
            refused.msl_version = 30000u;
            EXPECT_FALSE(compile_spirv_to_msl(spirv.spirv.data(),
                                              spirv.spirv.size(), spirv.stage,
                                              refused)
                             .valid())
                << name;
            msl_options.msl_version = 30100u;
        }
        const auto msl = compile_spirv_to_msl(
            spirv.spirv.data(), spirv.spirv.size(), spirv.stage, msl_options);
        ASSERT_TRUE(msl.valid()) << name;
        const std::string text = msl.msl_text();
        EXPECT_EQ(text.find("raster_order_group(0)") != std::string::npos,
                  name == "ps_rov")
            << name << "\n" << text;
        if (spirv.stage == ShaderStage::Vertex) {
            vertex_msl = text;
            continue;
        }
        if (spirv.stage == ShaderStage::Fragment) {
            fragments.emplace_back(name, text);
            continue;
        }
        ASSERT_EQ(spirv.stage, ShaderStage::Compute) << name;
        BackendComputePipelineDesc pd{};
        pd.compute_shader_msl = text;
        pd.compute_entry_point = "main0";
        pd.cache_key = std::hash<std::string>{}(text);
        auto pipeline = device.create_compute_pipeline(pd);
        EXPECT_TRUE(pipeline && pipeline->valid()) << name << "\n" << text;
    }
    ASSERT_FALSE(vertex_msl.empty());
    ASSERT_EQ(fragments.size(), 3u);  // ps_arrays, ps_rov, ps_ops
    // ps_rov reads `nointerpolation uint id : ID` (user(locn1)), which
    // vs_arrays does not write: link it with a vertex function that does.
    const std::string rov_vertex_msl =
        "#include <metal_stdlib>\nusing namespace metal;\n"
        "struct VOut { float4 pos [[position]]; uint4 id [[user(locn1)]]; };\n"
        "vertex VOut main0(uint vid [[vertex_id]]) {\n"
        "    VOut o; o.pos = float4(0.0, 0.0, 0.0, 1.0); o.id = uint4(vid);\n"
        "    return o;\n}\n";
    for (const auto& [name, fragment_msl] : fragments) {
        BackendPipelineDesc desc{};
        desc.vertex_shader_msl = name == "ps_rov" ? rov_vertex_msl : vertex_msl;
        desc.fragment_shader_msl = fragment_msl;
        desc.vertex_entry_point = "main0";
        desc.fragment_entry_point = "main0";
        desc.color_format = PixelFormat::RGBA8Unorm;
        desc.cache_key =
            std::hash<std::string>{}(desc.vertex_shader_msl + fragment_msl);
        auto pipeline = device.create_pipeline(desc);
        EXPECT_TRUE(pipeline && pipeline->valid())
            << name << "\n--- vertex ---\n" << desc.vertex_shader_msl
            << "\n--- fragment ---\n" << fragment_msl;
    }
}

// Resource binding tiers 2 and 3: EVERY unbounded t#, u# and b# array of
// each corpus shader read as a descriptor-heap window (DxbcTranslationOptions::
// heap_window) -- texu[] (Texture2D), rb[] (ByteAddressBuffer), depth[]
// (Texture2D<float>), the UAV and constant-buffer arrays -- each of them one
// unbounded segment, with the view-size, null-flag, typed-bias and
// constant-buffer-limit side lookups on. Its MSL is one argument buffer at the
// window's Metal index that every window array aliases at id(0), and the
// Metal compiler accepts it.
TEST(Sm51Gpu, HeapWindowShadersCompileToMetal) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) {
        GTEST_SKIP() << "no Tier-2 argument buffers";
    }
    u32 windowed = 0;
    std::set<std::string> tables;
    u32 constant_tables = 0;
    u32 device_tables = 0;
    std::vector<Sm51Blob> blobs(std::begin(kSm51Blobs), std::end(kSm51Blobs));
    blobs.push_back({"cs_spans", heapwin_cs_spans, sizeof(heapwin_cs_spans)});
    blobs.push_back({"cs_typed_f", heapwin_cs_typed_f, sizeof(heapwin_cs_typed_f)});
    blobs.push_back({"cs_typed_u", heapwin_cs_typed_u, sizeof(heapwin_cs_typed_u)});
    blobs.push_back({"cs_typed_i", heapwin_cs_typed_i, sizeof(heapwin_cs_typed_i)});
    for (const auto& blob : blobs) {
        const std::string name = blob.name;
        if (name == "ps_rov") continue;
        const auto c = parse_dxbc(blob.code, blob.size);
        ASSERT_TRUE(c.valid()) << name;
        std::vector<const DxbcBindingDeclaration*> windows;
        for (const auto& d : c.binding_declarations) {
            if (d.unbounded() &&
                d.register_class != DxbcRegisterClass::Sampler) {
                windows.push_back(&d);
            }
        }
        if (windows.empty()) continue;
        ++windowed;
        PackedLayout layout = packed_layout(c);
        DxbcTranslationOptions options{};
        options.register_remap = layout.remap;
        for (u32 k = 0; k < windows.size(); ++k) {
            const auto* window = windows[k];
            options.register_remap.insert(
                options.register_remap.begin(),
                {window->register_class, window->space, window->lower,
                 kDescriptorHeapWindowLength, SPIRV_HEAP_WINDOW_DESCRIPTOR_SET,
                 k});
            DxbcTranslationOptions::DescriptorHeapWindow::Array array{};
            array.register_class = window->register_class;
            array.space = window->space;
            array.first_register = window->lower;
            array.segments.push_back({0u, kDxbcUnboundedRange, 1u + k});
            options.heap_window.arrays.push_back(array);
        }
        const u32 cbv_end = layout.slots[0];
        options.heap_window.enabled = true;
        options.heap_window.descriptor_set = SPIRV_HEAP_WINDOW_DESCRIPTOR_SET;
        options.heap_window.params_binding = cbv_end;
        options.heap_window.side_binding = cbv_end + 1;
        options.view_size_buffer.enabled = true;
        options.view_size_buffer.srv = true;
        options.view_size_buffer.srv_binding = cbv_end + 2;
        options.null_descriptors.enabled = true;
        options.null_descriptors.srv = true;
        options.null_descriptors.srv_binding = cbv_end + 3;
        options.typed_buffer_bias_buffer.enabled = true;
        options.typed_buffer_bias_buffer.srv = true;
        options.typed_buffer_bias_buffer.srv_binding = cbv_end + 4;
        options.view_size_buffer.uav = true;
        options.view_size_buffer.uav_binding = cbv_end + 5;
        options.null_descriptors.uav = true;
        options.null_descriptors.uav_binding = cbv_end + 6;
        options.typed_buffer_bias_buffer.uav = true;
        options.typed_buffer_bias_buffer.uav_binding = cbv_end + 7;
        options.constant_buffer_limits.enabled = true;
        options.constant_buffer_limits.binding = cbv_end + 8;
        // cs_arrays has an unbounded sampler array, which leaves no room for
        // the second samplers the records come with.
        options.sampler_state_buffer.enabled = name != "cs_arrays";
        options.sampler_state_buffer.binding = cbv_end + 9;
        options.emulate_geometry_with_compute =
            c.stage == ShaderStage::Geometry;
        options.emulate_tessellation =
            c.stage == ShaderStage::Hull || c.stage == ShaderStage::Domain;
        options.domain_to_compute = c.stage == ShaderStage::Domain;
        const auto spirv = translate_dxbc_to_spirv(c, options);
        ASSERT_TRUE(spirv.valid()) << name << ": " << spirv.failure;
        std::array<u32, 4> slots = layout.slots;
        slots[0] = std::max(slots[0], cbv_end + 10);
        auto msl_options = table_options(slots);
        msl_options.heap_window.enabled = true;
        msl_options.heap_window.descriptor_set = SPIRV_HEAP_WINDOW_DESCRIPTOR_SET;
        msl_options.heap_window.metal_buffer_index =
            BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE +
            BACKEND_DESCRIPTOR_SET_HEAP_WINDOW;
        if (spirv.uses_typed_uav_atomics) msl_options.msl_version = 30100u;
        const auto msl = compile_spirv_to_msl(
            spirv.spirv.data(), spirv.spirv.size(), spirv.stage, msl_options);
        ASSERT_TRUE(msl.valid()) << name;
        const std::string text = msl.msl_text();
        // A shader that may read the auxiliary region (tiled status, or a
        // counter instruction) declares every window array at twice the
        // length (kDescriptorHeapWindowAuxBinding).
        EXPECT_TRUE(text.find(std::to_string(kDescriptorHeapWindowLength)) != std::string::npos ||
                    text.find(std::to_string(2u * kDescriptorHeapWindowLength)) != std::string::npos)
            << name << "\n" << text;
        EXPECT_NE(text.find("[[buffer(" +
                            std::to_string(BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE +
                                           BACKEND_DESCRIPTOR_SET_HEAP_WINDOW) +
                            ")]]"),
                  std::string::npos)
            << name << "\n" << text;
        // The tables beside the shader's own resources, which nothing
        // writes while it runs, are in the constant address space: where they
        // are declared and where a function takes one. Only a compute shader
        // that writes no texture and no typed buffer keeps them in device
        // memory.
        const bool constant = spirv.stage != ShaderStage::Compute ||
                              text.find("access::write") != std::string::npos ||
                              text.find("access::read_write") != std::string::npos;
        ++(constant ? constant_tables : device_tables);
        std::istringstream declarations(text);
        for (std::string line; std::getline(declarations, line);) {
            const usize table = line.find("* vitreo_");
            if (table == std::string::npos || line.find(" [[id(") == std::string::npos ||
                line.find("vitreo_heap_window_base") != std::string::npos) {
                continue;
            }
            const usize type = line.rfind(' ', table) + 1u;
            EXPECT_EQ(line.substr(0, type), constant ? "    constant " : "    const device ")
                << name << ": " << line;
            if (!constant) continue;
            const std::string use = "const device " + line.substr(type, table - type);
            EXPECT_EQ(text.find(use + "*"), std::string::npos) << name << "\n" << text;
            EXPECT_EQ(text.find(use + "&"), std::string::npos) << name << "\n" << text;
            tables.insert(line.substr(table + 2u, line.find(' ', table + 2u) - table - 2u));
        }
        // A side buffer the text reads is reported as read, so that the draw
        // binds it; a shader whose views are all windows reads none.
        const auto& reads = spirv.side_buffer_reads;
        const std::pair<const char*, bool> side_buffers[] = {
            {"vitreo_srv_view_sizes", reads.srv_view_sizes},
            {"vitreo_uav_view_sizes", reads.uav_view_sizes},
            {"vitreo_cbv_limits", reads.cbv_limits},
            {"vitreo_srv_null", reads.srv_null},
            {"vitreo_uav_null", reads.uav_null},
            {"vitreo_srv_typed_bias", reads.srv_typed_bias},
            {"vitreo_uav_typed_bias", reads.uav_typed_bias}};
        for (const auto& [buffer, read] : side_buffers) {
            if (text.find(std::string(".") + buffer) != std::string::npos) {
                EXPECT_TRUE(read) << name << ": " << buffer;
            }
            if (windows.size() == c.binding_declarations.size()) {
                EXPECT_FALSE(read) << name << ": " << buffer << "\n" << text;
            }
        }
        // The shader's own buffers keep their space.
        if (name == "cs_spans") EXPECT_NE(text.find("const device "), std::string::npos) << text;
        if (name == "cs_spans") {
            // Structured and raw reads run unconditionally, at the
            // function's own level: never inside an if. Only a raw read
            // across the end of its view tests each word, in an if.
            u32 loads = 0;
            u32 raw_loads = 0;
            std::istringstream lines(text);
            for (std::string line; std::getline(lines, line);) {
                const bool raw = line.find("_raw[") != std::string::npos;
                if (!raw && line.find("_structured[") == std::string::npos) continue;
                if (raw && line.ends_with(": 0u;")) continue;
                ++(raw ? raw_loads : loads);
                EXPECT_EQ(line.find_first_not_of(' '), 4u) << line;
            }
            EXPECT_GT(loads, 0u) << text;
            EXPECT_GT(raw_loads, 0u) << text;
        }
        if (name.rfind("cs_typed_", 0) == 0) {
            // A view's record is read at the function's own level, never
            // inside an if or the conversion.
            u32 records = 0;
            std::istringstream lines(text);
            for (std::string line; std::getline(lines, line);) {
                if (line.find("vitreo_heap_window_side)._m0[") == std::string::npos) continue;
                ++records;
                EXPECT_EQ(line.find_first_not_of(' '), 4u) << line;
            }
            EXPECT_GT(records, 0u) << text;
            // Every typed view of the window is memory: nothing asks the
            // record whether it is, and no path reads the slot as a texture.
            EXPECT_EQ(text.find(std::to_string(kTypedBufferRaw) + "u"), std::string::npos) << text;
        }
        if (spirv.stage != ShaderStage::Compute) continue;
        BackendComputePipelineDesc pd{};
        pd.compute_shader_msl = text;
        pd.compute_entry_point = "main0";
        pd.cache_key = std::hash<std::string>{}(text);
        auto pipeline = device.create_compute_pipeline(pd);
        EXPECT_TRUE(pipeline && pipeline->valid()) << name << "\n" << text;
    }
    EXPECT_GE(windowed, 2u);
    // All of them but vitreo_uav_typed_bias: no shader here has a typed
    // buffer UAV outside the window.
    const std::set<std::string> all = {
        "vitreo_cbv_limits",    "vitreo_heap_window_params", "vitreo_heap_window_side",
        "vitreo_sampler_state", "vitreo_srv_null",           "vitreo_srv_typed_bias",
        "vitreo_srv_view_sizes", "vitreo_uav_null",          "vitreo_uav_view_sizes"};
    EXPECT_EQ(tables, all);
    EXPECT_GT(constant_tables, 0u);
    EXPECT_GT(device_tables, 0u);
}

// cs_exec through the backend's descriptor tables, laid out as a D3D12
// frontend would resolve d3d12_sm51_exec_probe.c's root signature: one table
// per class, spaces packed into it by the remap, the unbounded ranges (rb[]
// in space 2, outr[] in space 1) last and sized by their table.
TEST(Sm51Gpu, ExecutionShaderMatchesWarp) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) {
        GTEST_SKIP() << "no Tier-2 argument buffers";
    }
    const Sm51Blob* blob = blob_named("cs_exec");
    ASSERT_NE(blob, nullptr);
    const auto c = parse_dxbc(blob->code, blob->size);
    ASSERT_TRUE(c.valid());

    using C = DxbcRegisterClass;
    DxbcTranslationOptions options{};
    options.register_remap = {
        // b0 space0 (the root constants) -> 0; b1-b3 space1 -> 1..3.
        {C::ConstantBuffer, 0, 0, 1, 0, 0},
        {C::ConstantBuffer, 1, 1, 3, 0, 1},
        // t0-t3 space1 -> 0..3, t2-t3 space3 -> 4..5, t8-t10 space0 ->
        // 6..8, t0.. space2 -> 9.. (to the end of the 12-slot table).
        {C::ShaderResource, 1, 0, 4, 1, 0},
        {C::ShaderResource, 3, 2, 2, 1, 4},
        {C::ShaderResource, 0, 8, 3, 1, 6},
        {C::ShaderResource, 2, 0, kDxbcUnboundedRange, 1, 9},
        // u0-u1 space0 -> 0..1, u0.. space1 -> 2.. (a 4-slot table).
        {C::UnorderedAccess, 0, 0, 2, 3, 0},
        {C::UnorderedAccess, 1, 0, kDxbcUnboundedRange, 3, 2},
    };
    const auto spirv = translate_dxbc_to_spirv(c, options);
    ASSERT_TRUE(spirv.valid()) << spirv.failure;
    const std::array<u32, 4> slots{4, 12, 0, 4};
    const auto msl = compile_spirv_to_msl(spirv.spirv.data(),
                                          spirv.spirv.size(),
                                          ShaderStage::Compute,
                                          table_options(slots));
    ASSERT_TRUE(msl.valid());
    BackendComputePipelineDesc pd{};
    pd.compute_shader_msl = msl.msl_text();
    pd.compute_entry_point = "main0";
    pd.cache_key = std::hash<std::string>{}(pd.compute_shader_msl);
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid()) << pd.compute_shader_msl;

    // The probe's inputs (d3d12_sm51_exec_probe.c's header).
    const std::array<u32, 4> root{2u, 1u, 0u, 0u};
    auto root_cb = buffer(root.data(), 256, false, true);
    std::vector<std::unique_ptr<BackendBuffer>> cbs, sbs, rbs, tbs, outs, outr;
    std::vector<std::unique_ptr<BackendTextureBuffer>> tb_views;
    std::vector<std::unique_ptr<BackendTexture2D>> textures;
    for (u32 k = 0; k < 3; ++k) {
        std::array<u32, 64> cb{};
        for (u32 j = 0; j < 2; ++j) {
            for (u32 ch = 0; ch < 4; ++ch) {
                cb[j * 4 + ch] = 0x10000u * (k + 1) + 0x100u * j + ch;
            }
        }
        cbs.push_back(buffer(cb.data(), sizeof(cb), false, true));
    }
    for (u32 k = 0; k < 4; ++k) {
        std::array<u32, 32> sb{};
        for (u32 e = 0; e < 16; ++e) {
            sb[e * 2] = 1000u * (k + 1) + e;
            sb[e * 2 + 1] = 7u * e + k;
        }
        sbs.push_back(buffer(sb.data(), sizeof(sb), false));
    }
    for (u32 k = 0; k < 3; ++k) {
        std::array<u32, 8> rb{};
        for (u32 w = 0; w < 8; ++w) rb[w] = 0x1000u * (k + 1) + 3u * w;
        rbs.push_back(buffer(rb.data(), sizeof(rb), false));
    }
    for (u32 k = 0; k < 2; ++k) {
        std::array<u32, 8> tb{};
        for (u32 e = 0; e < 8; ++e) tb[e] = 500u * (k + 1) + e * e;
        tbs.push_back(buffer(tb.data(), sizeof(tb), false));
        tb_views.push_back(device.create_texture_buffer(
            *tbs.back(), PixelFormat::R32Uint, 0, 8, false));
        ASSERT_TRUE(tb_views.back() && tb_views.back()->valid());
    }
    for (u32 k = 0; k < 3; ++k) {
        std::array<u32, 16> texels{};
        for (u32 y = 0; y < 4; ++y) {
            for (u32 x = 0; x < 4; ++x) {
                texels[y * 4 + x] = 0x100000u * (k + 1) + 16u * y + x;
            }
        }
        BackendTexture2DDesc td{};
        td.width = td.height = 4;
        td.pixel_format = PixelFormat::R32Uint;
        td.shader_resource = true;
        textures.push_back(device.create_texture_2d(td, texels.data(), 16));
        ASSERT_NE(textures.back(), nullptr);
    }
    const std::vector<u32> zeros(256, 0u);
    for (u32 k = 0; k < 2; ++k) {
        outs.push_back(buffer(zeros.data(), 32 * 16, true));
        outr.push_back(buffer(zeros.data(), 256 * 4, true));
    }

    auto cb_table = device.create_descriptor_table(
        {slots[0], BackendDescriptorClass::Buffer});
    auto srv_table = device.create_descriptor_table(
        {slots[1], BackendDescriptorClass::Texture});
    auto uav_table = device.create_descriptor_table(
        {slots[3], BackendDescriptorClass::Buffer});
    ASSERT_TRUE(cb_table && srv_table && uav_table);
    ASSERT_TRUE(cb_table->set_buffer(0, root_cb.get(), 0));
    for (u32 k = 0; k < 3; ++k) {
        ASSERT_TRUE(cb_table->set_buffer(1 + k, cbs[k].get(), 0));
    }
    BackendTextureViewDesc view{};
    view.dimension = BackendTextureViewDimension::Texture2D;
    view.mip_levels = 1;
    view.array_size = 1;
    for (u32 k = 0; k < 4; ++k) {
        ASSERT_TRUE(srv_table->set_buffer(k, sbs[k].get(), 0));
    }
    for (u32 k = 0; k < 2; ++k) {
        ASSERT_TRUE(srv_table->set_texture_buffer(4 + k, tb_views[k].get()));
    }
    for (u32 k = 0; k < 3; ++k) {
        ASSERT_TRUE(srv_table->set_texture(6 + k, textures[k].get(), view));
        ASSERT_TRUE(srv_table->set_buffer(9 + k, rbs[k].get(), 0));
    }
    for (u32 k = 0; k < 2; ++k) {
        ASSERT_TRUE(uav_table->set_buffer(k, outs[k].get(), 0));
        ASSERT_TRUE(uav_table->set_buffer(2 + k, outr[k].get(), 0));
    }

    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = call.group_count_y = call.group_count_z = 1;
    call.threads_per_group_x = 64;
    call.threads_per_group_y = call.threads_per_group_z = 1;
    call.descriptor_tables[0] = cb_table.get();
    call.descriptor_tables[1] = srv_table.get();
    call.descriptor_tables[3] = uav_table.get();
    ASSERT_TRUE(device.dispatch(call));
    ASSERT_TRUE(device.wait_idle());

    // Printed as the probe prints it.
    std::vector<std::string> lines{"d3d12_sm51_exec_probe: cs_exec on WARP12"};
    char line[160];
    for (u32 k = 0; k < 2; ++k) {
        std::array<u32, 128> v{};
        ASSERT_TRUE(outs[k]->read(0, v.data(), sizeof(v)));
        for (u32 e = 0; e < 32; ++e) {
            std::snprintf(line, sizeof(line),
                          "outs%u %02u: %08x %08x %08x %08x", k, e, v[e * 4],
                          v[e * 4 + 1], v[e * 4 + 2], v[e * 4 + 3]);
            lines.emplace_back(line);
        }
    }
    for (u32 k = 0; k < 2; ++k) {
        std::array<u32, 256> r{};
        ASSERT_TRUE(outr[k]->read(0, r.data(), sizeof(r)));
        for (u32 w = 0; w < 256; w += 8) {
            std::snprintf(line, sizeof(line),
                          "outr%u %03u: %08x %08x %08x %08x %08x %08x %08x "
                          "%08x",
                          k, w, r[w], r[w + 1], r[w + 2], r[w + 3], r[w + 4],
                          r[w + 5], r[w + 6], r[w + 7]);
            lines.emplace_back(line);
        }
    }

    const std::vector<std::string> expected = expected_section("cs_exec");
    ASSERT_EQ(lines.size(), expected.size());
    for (usize i = 0; i < lines.size(); ++i) {
        EXPECT_EQ(lines[i], expected[i]) << "line " << i + 1;
    }
}

// cs_bias: the per-descriptor sampler state Metal samplers lack, read from
// DxbcTranslationOptions::sampler_state_buffer -- s1 of a sampler array
// carries MipLODBias +1, both carry a POINT mip filter -- matches what
// WARP12 read through the same descriptors (d3d12_sm51_exec_probe.c
// sampler_bias(): SampleLevel of mips 1.0 / 2.0 / 3.0 at LOD 0..1.5, the
// .5 ties rounding up, 7.18.10).
TEST(Sm51Gpu, SamplerStateBufferAppliesBiasAndPointMip) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_descriptor_tables()) {
        GTEST_SKIP() << "no Tier-2 argument buffers";
    }
    const Sm51Blob* blob = blob_named("cs_bias");
    ASSERT_NE(blob, nullptr);
    const auto c = parse_dxbc(blob->code, blob->size);
    using C = DxbcRegisterClass;
    DxbcTranslationOptions options{};
    // s0-s1 space1 -> set 2 slots 4-5 (so the record index is the binding,
    // not the element); the state buffer rides in the CB table's slot 3.
    options.register_remap = {
        {C::ShaderResource, 0, 0, 1, 1, 0},
        {C::UnorderedAccess, 0, 0, 1, 3, 0},
        {C::Sampler, 1, 0, 2, 2, 4},
    };
    options.sampler_state_buffer = {true, 0, 3};
    // Real samplers are bindings 4 and 5. Twins follow them (the D3D12
    // frontend uses the same base: one past the real slots).
    options.border_twin_binding_base = 6;
    const auto spirv = translate_dxbc_to_spirv(c, options);
    ASSERT_TRUE(spirv.valid()) << spirv.failure;
    const std::array<u32, 4> slots{4, 1, 12, 1};
    const auto msl = compile_spirv_to_msl(spirv.spirv.data(),
                                          spirv.spirv.size(),
                                          ShaderStage::Compute,
                                          table_options(slots));
    ASSERT_TRUE(msl.valid());
    BackendComputePipelineDesc pd{};
    pd.compute_shader_msl = msl.msl_text();
    pd.compute_entry_point = "main0";
    pd.cache_key = std::hash<std::string>{}(pd.compute_shader_msl);
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid()) << pd.compute_shader_msl;

    // Mip m of a 4x4 R32_FLOAT texture holds m + 1.0.
    BackendTexture2DDesc td{};
    td.width = td.height = 4;
    td.mip_levels = 3;
    td.pixel_format = PixelFormat::R32Float;
    td.shader_resource = true;
    auto texture = device.create_texture_2d(td, nullptr, 0);
    ASSERT_NE(texture, nullptr);
    for (u32 mip = 0; mip < 3; ++mip) {
        const u32 size = 4u >> mip;
        const std::vector<float> texels(size * size, float(mip + 1));
        ASSERT_TRUE(texture->update(mip, texels.data(), size * 4));
    }
    const std::vector<float> zeros(16, 0.0f);
    auto output = buffer(zeros.data(), 64, true);
    // The records: {MipLODBias, flags, 0, 0} for bindings 4 and 5.
    std::array<u32, 6 * kSamplerStateRecordWords> records{};
    const float biases[2] = {0.0f, 1.0f};
    for (u32 k = 0; k < 2; ++k) {
        u32 bits = 0;
        std::memcpy(&bits, &biases[k], 4);
        records[(4 + k) * kSamplerStateRecordWords + kSamplerStateBiasWord] =
            bits;
        records[(4 + k) * kSamplerStateRecordWords + kSamplerStateFlagsWord] =
            kSamplerStatePointMip;
    }
    auto state = buffer(records.data(), sizeof(records), false);

    auto cb_table = device.create_descriptor_table(
        {slots[0], BackendDescriptorClass::Buffer});
    auto srv_table = device.create_descriptor_table(
        {slots[1], BackendDescriptorClass::Texture});
    auto sampler_table = device.create_descriptor_table(
        {slots[2], BackendDescriptorClass::Sampler});
    auto uav_table = device.create_descriptor_table(
        {slots[3], BackendDescriptorClass::Buffer});
    ASSERT_TRUE(cb_table && srv_table && sampler_table && uav_table);
    ASSERT_TRUE(cb_table->set_buffer(3, state.get(), 0));
    BackendTextureViewDesc view{};
    view.dimension = BackendTextureViewDimension::Texture2D;
    view.mip_levels = 3;
    view.array_size = 1;
    ASSERT_TRUE(srv_table->set_texture(0, texture.get(), view));
    ASSERT_TRUE(uav_table->set_buffer(0, output.get(), 0));
    for (u32 k = 0; k < 2; ++k) {
        // D3D12_FILTER_MIN_MAG_MIP_POINT, clamp, MinLOD 0, MaxLOD FLT_MAX;
        // the bias is the record's, not the Metal sampler's.
        BackendSamplerDesc sampler{};
        sampler.min_filter = sampler.mag_filter = sampler.mip_filter =
            BackendFilter::Nearest;
        sampler.address_u = sampler.address_v = sampler.address_w =
            BackendAddressMode::Clamp;
        ASSERT_TRUE(sampler_table->set_sampler(4 + k, sampler));
    }

    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = call.group_count_y = call.group_count_z = 1;
    call.threads_per_group_x = 8;
    call.threads_per_group_y = call.threads_per_group_z = 1;
    call.descriptor_tables[0] = cb_table.get();
    call.descriptor_tables[1] = srv_table.get();
    call.descriptor_tables[2] = sampler_table.get();
    call.descriptor_tables[3] = uav_table.get();
    ASSERT_TRUE(device.dispatch(call));
    ASSERT_TRUE(device.wait_idle());
    std::array<float, 16> values{};
    ASSERT_TRUE(output->read(0, values.data(), sizeof(values)));

    std::vector<std::string> lines{"d3d12_sm51_exec_probe: cs_bias on WARP12"};
    char line[96];
    for (u32 k = 0; k < 8; ++k) {
        std::snprintf(line, sizeof(line), "bias t%u s%u lod %.1f: %.1f", k,
                      k & 1u, double((k >> 1) * 0.5f), double(values[k]));
        lines.emplace_back(line);
    }
    EXPECT_EQ(lines, expected_section("cs_bias"));

    // VulkanOn12's non-normalized-coordinate contract: one-mip 2D SRV,
    // point/clamp sampling, LOD clamps0. At coordinate(0.5,0.5), texel
    // coordinates select the first texel; normalized coordinates do not.
    // cs_bias threads0/1 both use explicit LOD0, so those two are valid in
    // both modes. Changing the same records also tests returning to normal
    // sampling after the process-wide feature has become enabled.
    std::array<float, 16> spatial{};
    spatial.fill(1.0f);
    spatial[0] = 9.0f;
    ASSERT_TRUE(texture->update(0, spatial.data(), 4u * sizeof(float)));
    view.mip_levels = 1;
    ASSERT_TRUE(srv_table->set_texture(0, texture.get(), view));
    for (u32 k = 0; k < 2; ++k) {
        records[(4 + k) * kSamplerStateRecordWords + kSamplerStateBiasWord] = 0;
        BackendSamplerDesc sampler{};
        sampler.min_filter = sampler.mag_filter = sampler.mip_filter = BackendFilter::Nearest;
        sampler.address_u = sampler.address_v = sampler.address_w = BackendAddressMode::Clamp;
        sampler.lod_max_clamp = 0;
        ASSERT_TRUE(sampler_table->set_sampler(4 + k, sampler));
    }
    for (const bool non_normalized : {false, true, false}) {
        if (non_normalized) enable_sampler_feature(SamplerFeature::NonNormalized);
        for (u32 k = 0; k < 2; ++k)
            records[(4 + k) * kSamplerStateRecordWords + kSamplerStateFlagsWord] =
                kSamplerStatePointMip | (non_normalized ? kSamplerStateNonNormalized : 0u);
        ASSERT_TRUE(state->update(0, records.data(), sizeof(records)));
        ASSERT_TRUE(cb_table->set_buffer(3, state.get(), 0));
        ASSERT_TRUE(device.dispatch(call));
        ASSERT_TRUE(device.wait_idle());
        ASSERT_TRUE(output->read(0, values.data(), sizeof(values)));
        EXPECT_EQ(values[0], non_normalized ? 9.0f : 1.0f);
        EXPECT_EQ(values[1], non_normalized ? 9.0f : 1.0f);
    }
}
