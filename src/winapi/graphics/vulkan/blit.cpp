// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"

#include "core/memory/guest_memory.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/backend_render_pass.hpp"
#include "graphics/shaders/glsl_to_spirv.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/formats.hpp"
#include "winapi/graphics/vulkan/handle_args.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "winapi/graphics/vulkan/warn_once.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <set>
#include <string>

/// @file blit.cpp
/// @brief vkCmdBlitImage.
///
/// Contract: Vulkan spec "Image Copies With Scaling" (vkCmdBlitImage,
/// VkImageBlit): each destination texel at (u, v, w) in [dstOffsets[0],
/// dstOffsets[1]) reads the source at the linearly mapped coordinate in
/// [srcOffsets[0], srcOffsets[1]) -- reversed offsets mirror -- with
/// VK_FILTER_NEAREST or VK_FILTER_LINEAR, clamped to the source level's edge,
/// converting between the formats (sRGB decoded and encoded). Integer formats
/// blit only to integer formats of the same signedness, nearest; depth and
/// stencil only to the same format, nearest.
///
/// Each destination layer (or 3D slice) is one draw of a viewport-filling
/// quad whose fragment shader samples the source level (GLSL compiled through
/// the shared SPIR-V -> MSL path). A depth aspect is written through the
/// fragment depth; a blit including the stencil aspect is a copy when it does
/// not scale or mirror, and refused otherwise (no stencil export path).

namespace vitreo::winapi::inline vulkan {
namespace {
namespace l = vulkan_instance_layout;
namespace vf = vulkan_formats;
using vulkan_args::read_handle64;

using vulkan_diag::warn_once;

constexpr const char* kBlitVertex = R"(
#version 450
layout(push_constant) uniform P { vec4 rect; vec4 extra; } p;
layout(location = 0) out vec3 uvw;
void main() {
    vec2 c = vec2(float(gl_VertexIndex & 1), float(gl_VertexIndex >> 1));
    gl_Position = vec4(c.x * 2.0 - 1.0, 1.0 - c.y * 2.0, 0.0, 1.0);
    uvw = vec3(mix(p.rect.x, p.rect.z, c.x), mix(p.rect.y, p.rect.w, c.y), p.extra.x);
}
)";

/// Fragment variants: (output kind, source dimension).
std::string blit_fragment(int kind, bool volume) {
    // kind: 0 float, 1 uint, 2 sint, 3 depth.
    const char* prefix = kind == 1 ? "u" : kind == 2 ? "i" : "";
    const std::string sampler = std::string(prefix) + (volume ? "sampler3D" : "sampler2DArray");
    std::string s = "#version 450\nlayout(push_constant) uniform P { vec4 rect; vec4 extra; } p;\n"
                    "layout(location = 0) in vec3 uvw;\n"
                    "layout(binding = 0) uniform " + sampler + " src;\n";
    if (kind == 3) {
        s += "void main() { gl_FragDepth = textureLod(src, uvw, p.extra.y).r; }\n";
    } else if (kind == 0) {
        s += "layout(location = 0) out vec4 o;\nvoid main() { o = textureLod(src, uvw, p.extra.y); }\n";
    } else {
        const std::string out = kind == 1 ? "uvec4" : "ivec4";
        s += "layout(location = 0) out " + out + " o;\nvoid main() {\n    int lod = int(p.extra.y);\n";
        if (volume) {
            s += "    ivec3 size = textureSize(src, lod);\n"
                 "    o = texelFetch(src, clamp(ivec3(floor(uvw * vec3(size))), ivec3(0), size - 1), lod);\n";
        } else {
            s += "    ivec3 size = textureSize(src, lod);\n"
                 "    ivec2 at = clamp(ivec2(floor(uvw.xy * vec2(size.xy))), ivec2(0), size.xy - 1);\n"
                 "    o = texelFetch(src, ivec3(at, int(uvw.z)), lod);\n";
        }
        s += "}\n";
    }
    return s;
}

} // namespace

const VulkanManager::BlitPipeline* VulkanManager::blit_pipeline(int kind, bool volume, ::vitreo::graphics::PixelFormat target) {
    const u64 key = (static_cast<u64>(kind) << 40) | (u64{volume} << 32) | static_cast<u64>(target);
    if (const auto it = m_blit_pipelines.find(key); it != m_blit_pipelines.end()) return &it->second;
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions glsl{};
    glsl.vulkan_semantics = true;
    std::vector<u32> vs_spirv, fs_spirv;
    if (!::vitreo::graphics::compile_glsl_to_spirv(kBlitVertex, ::vitreo::graphics::ShaderStage::Vertex, glsl, vs_spirv) ||
        !::vitreo::graphics::compile_glsl_to_spirv(blit_fragment(kind, volume).c_str(), ::vitreo::graphics::ShaderStage::Fragment, glsl,
                                         fs_spirv)) {
        std::fprintf(stderr, "[vulkan] blit GLSL failed to compile\n");
        return nullptr;
    }
    ::vitreo::graphics::MslCompileOptions options{};
    ::vitreo::graphics::BackendPipelineDesc desc{};
    const auto vs = ::vitreo::graphics::compile_spirv_to_msl(vs_spirv.data(), vs_spirv.size(), ::vitreo::graphics::ShaderStage::Vertex,
                                                   options, {}, &desc.vertex_entry_point);
    const auto fs = ::vitreo::graphics::compile_spirv_to_msl(fs_spirv.data(), fs_spirv.size(), ::vitreo::graphics::ShaderStage::Fragment,
                                                   options, {}, &desc.fragment_entry_point);
    if (!vs.valid() || !fs.valid()) {
        std::fprintf(stderr, "[vulkan] blit shader translation failed: %s%s\n", vs.failure.c_str(), fs.failure.c_str());
        return nullptr;
    }
    BlitPipeline entry;
    for (const auto& binding : fs.bindings) {
        if (binding.type == ::vitreo::graphics::BindingType::Sampler) entry.sampler_index = binding.mtl_index;
        else entry.texture_index = binding.mtl_index;
    }
    desc.vertex_shader_msl = vs.msl_text();
    desc.fragment_shader_msl = fs.msl_text();
    desc.vertex_math_mode = desc.fragment_math_mode = ::vitreo::graphics::BackendMathMode::Safe;
    if (kind == 3) {
        desc.depth_attachment = true;
        desc.depth_format = target;
    } else {
        desc.color_format = desc.color_formats[0] = target;
    }
    desc.input_primitive_class = ::vitreo::graphics::BackendPrimitiveClass::Triangle;
    desc.cache_key = std::hash<std::string>{}(desc.fragment_shader_msl) ^ (key * 0x9e3779b97f4a7c15ull);
    ::vitreo::graphics::last_pipeline_failure().clear();
    entry.pipeline = m_backend->create_pipeline(desc);
    if (!entry.pipeline || !entry.pipeline->valid()) {
        std::fprintf(stderr, "[vulkan] blit pipeline creation failed: %s\n", ::vitreo::graphics::last_pipeline_failure().c_str());
        return nullptr;
    }
    return &m_blit_pipelines.emplace(key, std::move(entry)).first->second;
}

void VulkanManager::impl_vkCmdBlitImage(Marshaler& m) {
    std::lock_guard lock(m_queue_mutex);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    state.recording_failed = true;
    if (state.active_pass) return;
    // (cb, srcImage, srcImageLayout, dstImage, dstImageLayout, count, pRegions, filter)
    usize index = 1;
    const auto source = m_images.find(read_handle64(m, index));
    const u32 source_layout = m.arg32(index++);
    const auto destination = m_images.find(read_handle64(m, index));
    const u32 destination_layout = m.arg32(index++);
    const u32 count = m.arg32(index++);
    const GuestAddr regions = m.arg_ptr(index++);
    const u32 filter = m.arg32(index);
    if (source == m_images.end() || destination == m_images.end() || !count || !regions ||
        source->second.device != state.device || destination->second.device != state.device ||
        !source->second.bound || !destination->second.bound || !source->second.format ||
        !destination->second.format || !(source->second.usage & l::image_transfer_src) ||
        !(destination->second.usage & l::image_transfer_dst) || filter > l::filter_linear ||
        (source_layout != l::layout_general && source_layout != l::layout_transfer_src) ||
        (destination_layout != l::layout_general && destination_layout != l::layout_transfer_dst)) return;
    auto& src = source->second;
    auto& dst = destination->second;
    const auto& sf = *src.format;
    const auto& df = *dst.format;
    // VUID-vkCmdBlitImage-srcImage-00233/-dstImage-00234 (single-sampled),
    // -srcImage-00229/-00230 (integer signedness), -srcImage-00231 (depth
    // formats match), -filter-02001 (nearest for integer and depth),
    // srcImage-01999 / dstImage-02000 (BLIT_SRC / BLIT_DST features). A
    // compressed source (BLIT_SRC) is sampled through the float pipeline;
    // no compressed format is a blit destination.
    if (src.samples != 1 || dst.samples != 1 || vf::is_compressed(df) ||
        (sf.numeric == vf::Numeric::Uint) != (df.numeric == vf::Numeric::Uint) ||
        (sf.numeric == vf::Numeric::Sint) != (df.numeric == vf::Numeric::Sint) ||
        ((vf::is_depth_stencil(sf) || vf::is_depth_stencil(df)) && sf.vk != df.vk) ||
        (filter == l::filter_linear && (vf::is_integer(sf) || vf::is_depth_stencil(sf))) ||
        !((src.linear_tiling ? sf.linear : sf.optimal) & l::ff_blit_src) ||
        !((dst.linear_tiling ? df.linear : df.optimal) & l::ff_blit_dst)) return;
    const bool wide = m.cpu_is_64bit();
    const bool src_3d = src.image_type == l::image_type_3d, dst_3d = dst.image_type == l::image_type_3d;
    struct Blit {
        u32 aspect, smip, slayer, dmip, dlayer, layers;
        std::array<std::array<i32, 3>, 2> so, dof;
    };
    std::vector<Blit> list;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr at = regions + u64{i} * l::ImageBlit_size(wide);
        const auto read_u = [&](GuestAddr a) { return m.memory().read_u32(a).value_or(~0u); };
        Blit b{};
        const GuestAddr ss = at + l::ImageBlit_srcSubresource(wide), ds = at + l::ImageBlit_dstSubresource(wide);
        b.aspect = read_u(ss + l::ImageSubresourceLayers_aspectMask(wide));
        b.smip = read_u(ss + l::ImageSubresourceLayers_mipLevel(wide));
        b.slayer = read_u(ss + l::ImageSubresourceLayers_baseArrayLayer(wide));
        u32 slayers = read_u(ss + l::ImageSubresourceLayers_layerCount(wide));
        const u32 daspect = read_u(ds + l::ImageSubresourceLayers_aspectMask(wide));
        b.dmip = read_u(ds + l::ImageSubresourceLayers_mipLevel(wide));
        b.dlayer = read_u(ds + l::ImageSubresourceLayers_baseArrayLayer(wide));
        u32 dlayers = read_u(ds + l::ImageSubresourceLayers_layerCount(wide));
        if (slayers == l::remaining_layers) slayers = src.array_layers - std::min(b.slayer, src.array_layers);
        if (dlayers == l::remaining_layers) dlayers = dst.array_layers - std::min(b.dlayer, dst.array_layers);
        for (u32 k = 0; k < 2; ++k) {
            for (u32 c = 0; c < 3; ++c) {
                b.so[k][c] = static_cast<i32>(read_u(at + l::ImageBlit_srcOffsets(wide) + k * 12 + c * 4));
                b.dof[k][c] = static_cast<i32>(read_u(at + l::ImageBlit_dstOffsets(wide) + k * 12 + c * 4));
            }
        }
        // VUID-VkImageBlit-aspectMask-00238, -layerCount-08800, vkCmdBlitImage
        // -srcSubresource-01705/-dstSubresource-01706 (mips), -01707/-01708
        // (layers), -srcOffset-00243..00248 (inside the level; 2D z = 0..1).
        if (b.aspect != daspect || !b.aspect || (b.aspect & ~vf::aspects(sf)) || slayers != dlayers || !slayers ||
            b.smip >= src.mip_levels || b.dmip >= dst.mip_levels) return;
        if ((src_3d && (b.slayer || slayers != 1)) || (dst_3d && (b.dlayer || dlayers != 1))) return;
        if ((!src_3d && b.slayer + u64{slayers} > src.array_layers) ||
            (!dst_3d && b.dlayer + u64{dlayers} > dst.array_layers)) return;
        const auto inside = [](const ImageState& im, u32 mip, const std::array<std::array<i32, 3>, 2>& o) {
            const i64 lw = std::max(1u, im.width >> mip), lh = std::max(1u, im.height >> mip);
            const i64 ld = im.image_type == l::image_type_3d ? std::max(1u, im.depth >> mip) : 1;
            for (const auto& p : o) {
                if (p[0] < 0 || p[0] > lw || p[1] < 0 || p[1] > lh || p[2] < 0 || p[2] > ld) return false;
            }
            return im.image_type == l::image_type_3d || (std::min(o[0][2], o[1][2]) == 0 && std::max(o[0][2], o[1][2]) == 1);
        };
        if (!inside(src, b.smip, b.so) || !inside(dst, b.dmip, b.dof)) return;
        b.layers = slayers;
        list.push_back(b);
    }

    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (!capture.active()) return;
    for (const auto& b : list) {
        const i32 dx0 = std::min(b.dof[0][0], b.dof[1][0]), dx1 = std::max(b.dof[0][0], b.dof[1][0]);
        const i32 dy0 = std::min(b.dof[0][1], b.dof[1][1]), dy1 = std::max(b.dof[0][1], b.dof[1][1]);
        const i32 dz0 = std::min(b.dof[0][2], b.dof[1][2]), dz1 = std::max(b.dof[0][2], b.dof[1][2]);
        if (dx0 == dx1 || dy0 == dy1 || dz0 == dz1) continue;
        const bool stencil = (b.aspect & l::aspect_stencil) != 0;
        const bool unscaled = b.so[0] == b.dof[0] && b.so[1] == b.dof[1] && b.dof[0][0] < b.dof[1][0] &&
                              b.dof[0][1] < b.dof[1][1] && b.dof[0][2] < b.dof[1][2];
        if (stencil || (vf::is_depth_stencil(sf) && unscaled)) {
            // Same format (VUID-00231): an unscaled blit is a copy.
            if (!unscaled || b.aspect != vf::aspects(sf) || !src.texture || !dst.texture) {
                warn_once("vkCmdBlitImage: a scaled or mirrored stencil blit");
                return;
            }
            for (u32 i = 0; i < b.layers; ++i) {
                ::vitreo::graphics::BackendTextureLocation from{src.texture.get(), nullptr, b.smip, b.slayer + i,
                                                      static_cast<unsigned>(b.so[0][0]),
                                                      static_cast<unsigned>(b.so[0][1]), 0};
                ::vitreo::graphics::BackendTextureLocation to{dst.texture.get(), nullptr, b.dmip, b.dlayer + i,
                                                    static_cast<unsigned>(dx0), static_cast<unsigned>(dy0), 0};
                if (!m_backend->copy_texture_elements(to, from, dx1 - dx0, dy1 - dy0, 1)) return;
            }
            continue;
        }
        const int kind = vf::is_depth_stencil(df) ? 3 : sf.numeric == vf::Numeric::Uint ? 1
                                                       : sf.numeric == vf::Numeric::Sint ? 2 : 0;
        const auto* pipeline = blit_pipeline(kind, src_3d, dst.pixel_format);
        if (!pipeline) {
            warn_once("vkCmdBlitImage: blit pipeline for this format");
            return;
        }
        // Source coordinates at the destination rectangle's left/right,
        // top/bottom (mirrored where one pair of offsets is reversed),
        // normalized to the source level.
        const float sw = static_cast<float>(std::max(1u, src.width >> b.smip));
        const float sh = static_cast<float>(std::max(1u, src.height >> b.smip));
        const float sd = static_cast<float>(src_3d ? std::max(1u, src.depth >> b.smip) : 1u);
        const bool x_forward = b.dof[0][0] < b.dof[1][0], y_forward = b.dof[0][1] < b.dof[1][1];
        const float u_left = static_cast<float>(x_forward ? b.so[0][0] : b.so[1][0]) / sw;
        const float u_right = static_cast<float>(x_forward ? b.so[1][0] : b.so[0][0]) / sw;
        const float v_top = static_cast<float>(y_forward ? b.so[0][1] : b.so[1][1]) / sh;
        const float v_bottom = static_cast<float>(y_forward ? b.so[1][1] : b.so[0][1]) / sh;
        const u32 slices = dst_3d ? static_cast<u32>(dz1 - dz0) : b.layers;
        for (u32 i = 0; i < slices; ++i) {
            struct {
                float rect[4];
                float extra[4];
            } push{{u_left, v_top, u_right, v_bottom}, {0.0f, static_cast<float>(b.smip), 0.0f, 0.0f}};
            ::vitreo::graphics::BackendDrawCall call{};
            call.pipeline = pipeline->pipeline.get();
            call.topology = ::vitreo::graphics::BackendPrimitiveTopology::TriangleStrip;
            call.vertex_count = 4;
            call.vertex_constants = call.fragment_constants = &push;
            call.vertex_constants_size = call.fragment_constants_size = sizeof(push);
            ::vitreo::graphics::BackendSamplerDesc sampler{};
            sampler.min_filter = sampler.mag_filter =
                filter == l::filter_linear ? ::vitreo::graphics::BackendFilter::Linear : ::vitreo::graphics::BackendFilter::Nearest;
            sampler.mip_filter = ::vitreo::graphics::BackendFilter::Nearest;
            sampler.address_u = sampler.address_v = sampler.address_w = ::vitreo::graphics::BackendAddressMode::Clamp;
            call.samplers[pipeline->sampler_index] = sampler;
            if (src_3d) {
                // The source W at this destination slice (3D -> 3D maps the z
                // range; 2D -> 3D and 3D -> 2D map slice i to layer i).
                const bool z_forward = b.dof[0][2] < b.dof[1][2];
                const float sz0 = static_cast<float>(z_forward ? b.so[0][2] : b.so[1][2]);
                const float sz1 = static_cast<float>(z_forward ? b.so[1][2] : b.so[0][2]);
                const float t = dst_3d ? (static_cast<float>(i) + 0.5f) / static_cast<float>(slices)
                                       : (static_cast<float>(i) + 0.5f) / static_cast<float>(b.layers);
                push.extra[0] = (sz0 + (sz1 - sz0) * t) / sd;
                call.textures_3d[pipeline->texture_index] = src.texture3d.get();
            } else {
                call.textures[pipeline->texture_index] = src.texture.get();
                auto& view = call.texture_views[pipeline->texture_index];
                view.dimension = ::vitreo::graphics::BackendTextureViewDimension::Texture2DArray;
                view.most_detailed_mip = b.smip;
                view.mip_levels = 1;
                view.first_array_slice = b.slayer + (dst_3d ? 0u : i);
                view.array_size = 1;
                // BC1 RGB (stored BC1 RGBA) reads alpha as one.
                if (sf.alpha_one) view.component_mapping = (1u << 12) | (1u << 3) | (2u << 6) | (5u << 9);
                push.extra[1] = 0.0f;  // the view's own first level
            }
            call.viewport = {static_cast<float>(dx0), static_cast<float>(dy0), static_cast<float>(dx1 - dx0),
                             static_cast<float>(dy1 - dy0), 0.0f, 1.0f};
            call.scissor_enabled = true;
            call.scissor = {dx0, dy0, dx1, dy1};
            ::vitreo::graphics::BackendRenderPassDesc pass{};
            if (kind == 3) {
                pass.depth_stencil_target = dst.texture.get();
                pass.depth_level = b.dmip;
                pass.depth_slice = b.dlayer + i;
                call.depth_test_enabled = call.depth_write_enabled = true;
                call.depth_compare = ::vitreo::graphics::BackendCompare::Always;
                call.writes_color = false;
            } else if (dst_3d) {
                pass.color_targets_3d[0] = dst.texture3d.get();
                pass.color_depth_planes[0] = static_cast<unsigned>(dz0) + i;
                pass.color_formats[0] = dst.pixel_format;
                pass.color_levels[0] = b.dmip;
                pass.preserve_color_contents = true;
            } else {
                pass.color_targets[0] = dst.texture.get();
                pass.color_formats[0] = dst.pixel_format;
                pass.color_levels[0] = b.dmip;
                pass.color_slices[0] = b.dlayer + i;
                pass.preserve_color_contents = true;
            }
            auto render_pass = m_backend->create_render_pass_standalone(pass);
            if (!render_pass || !render_pass->valid()) return;
            const bool drawn = render_pass->draw(call);
            if (!render_pass->end() || !drawn) {
                warn_once("vkCmdBlitImage: backend refused the blit draw");
                return;
            }
        }
        for (u32 i = 0; i < b.layers; ++i) {
            state.recording->images.push_back({source->first, source_layout, source_layout, false, b.smip, b.slayer + i});
            state.recording->images.push_back({destination->first, destination_layout, destination_layout, false, b.dmip,
                                    b.dlayer + i});
        }
    }
    state.recording_failed = false;
}

} // namespace vitreo::winapi::vulkan
