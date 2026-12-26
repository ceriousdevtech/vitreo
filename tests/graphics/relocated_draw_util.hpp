// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file relocated_draw_util.hpp
/// @brief A solid-colour draw for the relocated-capture tests
///        (test_command_list.cpp, test_metal_buffer_rename.cpp): a
///        full-target triangle whose fragment colour is the float4 at the
///        start of fragment constant buffer 0, so the pixels say which bytes
///        -- which storage -- the draw read.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace vitreo::graphics::relocated_draw {

/// The target's side, in pixels.
inline constexpr unsigned kSide = 4;

/// A full-target triangle (vertex ids 0..2, read through an index buffer
/// when the draw is indexed) and cb0's first float4 as the colour. Fragment
/// constant buffer i is Metal buffer 2 + i (encode_draw).
[[nodiscard]] inline std::unique_ptr<BackendPipeline> colour_pipeline(
    GraphicsBackendDevice& device) {
    BackendPipelineDesc pd{};
    pd.vertex_shader_msl = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct Out { float4 position [[position]]; };
        vertex Out vmain(uint id [[vertex_id]]) {
            const float2 uv = float2(float((id << 1) & 2u), float(id & 2u));
            Out out;
            out.position = float4(uv * 2.0 - 1.0, 0.0, 1.0);
            return out;
        }
    )";
    pd.fragment_shader_msl = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct Out { float4 position [[position]]; };
        fragment float4 fmain(Out in [[stage_in]],
                              constant float4& colour [[buffer(2)]]) {
            return colour;
        }
    )";
    pd.vertex_entry_point = "vmain";
    pd.fragment_entry_point = "fmain";
    pd.color_format = PixelFormat::RGBA8Unorm;
    pd.input_primitive_class = BackendPrimitiveClass::Triangle;
    pd.cache_key = 0x5E10CA7E0001ull;
    return device.create_pipeline(pd);
}

[[nodiscard]] inline std::unique_ptr<BackendTexture2D> target(
    GraphicsBackendDevice& device) {
    BackendTexture2DDesc td{};
    td.width = td.height = kSide;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::RGBA8Unorm;
    td.render_target = true;
    td.shader_resource = true;
    auto texture = device.create_texture_2d(td, nullptr, 0);
    if (texture) (void)texture->clear_render_target({0.0f, 0.0f, 0.0f, 0.0f});
    return texture;
}

/// R8G8B8A8_UNORM of a colour whose components are 0 or 1, as a
/// little-endian word.
[[nodiscard]] inline std::uint32_t rgba8(const std::array<float, 4>& c) {
    std::uint32_t word = 0;
    for (unsigned i = 0; i < 4; ++i) {
        word |= static_cast<std::uint32_t>(c[i] * 255.0f + 0.5f) << (8u * i);
    }
    return word;
}

/// Every texel of @p texture, or empty when it cannot be read.
[[nodiscard]] inline std::vector<std::uint32_t> texels(
    BackendTexture2D& texture) {
    std::vector<std::uint32_t> out(kSide * kSide, 0xDEADBEEFu);
    if (!texture.readback(0, out.data(), kSide * 4u)) return {};
    return out;
}

[[nodiscard]] inline std::unique_ptr<BackendBuffer> constant_buffer(
    GraphicsBackendDevice& device, const std::array<float, 4>& colour) {
    BackendBufferDesc desc{};
    desc.byte_width = 16;
    desc.constant_buffer = true;
    return device.create_buffer(desc, colour.data());
}

/// Indices 0, 1, 2 as R16_UINT.
[[nodiscard]] inline std::unique_ptr<BackendBuffer> index_buffer(
    GraphicsBackendDevice& device) {
    const std::array<std::uint16_t, 4> indices{0, 1, 2, 0};
    BackendBufferDesc desc{};
    desc.byte_width = sizeof(indices);
    desc.index_buffer = true;
    return device.create_buffer(desc, indices.data());
}

/// One draw into @p into reading @p cb, indexed through @p ib when given:
/// a pass of its own, as a D3D11 draw makes. True when the draw was
/// recorded (into the immediate stream or this thread's capture).
[[nodiscard]] inline bool draw(GraphicsBackendDevice& device,
                               BackendPipeline& pipeline,
                               BackendTexture2D& into, BackendBuffer& cb,
                               BackendBuffer* ib = nullptr) {
    BackendRenderPassDesc pass_desc{};
    pass_desc.color_targets[0] = &into;
    pass_desc.color_formats[0] = PixelFormat::RGBA8Unorm;
    pass_desc.preserve_color_contents = true;
    auto pass = device.create_render_pass_standalone(pass_desc);
    if (!pass || !pass->valid()) return false;
    BackendDrawCall call{};
    call.pipeline = &pipeline;
    call.topology = BackendPrimitiveTopology::TriangleList;
    call.instance_count = 1;
    if (ib != nullptr) {
        call.index_buffer = ib;
        call.index_count = 3;
    } else {
        call.vertex_count = 3;
    }
    call.viewport = {0.0f, 0.0f, static_cast<float>(kSide),
                     static_cast<float>(kSide), 0.0f, 1.0f};
    call.fragment_constant_buffers[0] = &cb;
    const bool drew = pass->draw(call);
    const bool ended = pass->end();
    return drew && ended;
}

}  // namespace vitreo::graphics::relocated_draw
