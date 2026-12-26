// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"
#include "winapi/graphics/vulkan/refusal_log.hpp"
#include "winapi/graphics/vulkan/vulkan_switches.hpp"

#include "core/memory/guest_memory.hpp"
#include "graphics/contracts/backend_bindings.hpp"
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
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>

/// @file draws.cpp
/// @brief Vertex/index binding, dynamic state and draw commands.
///
/// Contract: Vulkan spec "Drawing Commands" (vkCmdDraw, vkCmdDrawIndexed,
/// vkCmdDrawIndirect, vkCmdDrawIndexedIndirect, vkCmdDrawIndirectCount,
/// vkCmdDrawIndexedIndirectCount and their valid usage), "Vertex Input
/// Description" (vkCmdBindVertexBuffers), vkCmdBindIndexBuffer, and the
/// vkCmdSet* dynamic-state commands.
///
/// Each draw is one backend render pass over the current subpass's
/// attachments with their contents preserved (the backend merges adjacent
/// passes). The vertex shader pulls its vertices through a table uploaded
/// per draw: one 8-byte address per pulled binding (its offset rounded down
/// to 4 bytes), then the address of the per-binding (bias, range) words
/// (spirv_vertex_pull.hpp). Metal has no triangle fans: a fan draws as a
/// triangle list whose indices are generated on the CPU (non-indexed) or by
/// a compute kernel that reads the guest's indices (and indirect command)
/// on the GPU. The indirect-count draws run a kernel that copies the first
/// min(count, maxDrawCount) commands and zeroes the rest, then draw
/// maxDrawCount commands from that copy.
///
/// Vertex shaders here cannot have side effects (vertexPipelineStoresAndAtomics
/// is not offered), so a draw that rasterizes nothing (rasterizer discard,
/// FRONT_AND_BACK culling of triangles, an empty scissor) is skipped.

namespace vitreo::winapi::inline vulkan {
namespace {
/// name the check that refused a draw (once per line);
/// a refused draw otherwise shows only as vkEndCommandBuffer's VK_ERROR_UNKNOWN.
bool refuse_draw(int line) {
    {
        static std::mutex mutex;
        static std::set<int> reported;
        std::lock_guard lock(mutex);
        if (reported.insert(line).second) std::fprintf(stderr, "[vulkan] draw refused at draws.cpp:%d\n", line);
    }
    return false;
}
namespace l = vulkan_instance_layout;
namespace vf = vulkan_formats;
using vulkan_args::read_handle64;

constexpr usize kUploadBlock = 1u << 20;
/// Blocks kept for the next recordings, all command buffers together.
constexpr usize kSpareUploadBlocks = 64;
constexpr usize kUploadAlign = 256;

using vulkan_diag::warn_once;

/// Triangle-fan expansion (spec "Triangle Fans": triangle i is vertices
/// i+1, i+2, 0 of the fan; with primitive restart a new fan starts after
/// each restart index). One invocation per output triangle; a triangle that
/// spans a restart, or lies within two vertices of its fan's start, is
/// written degenerate (no fragments).
constexpr const char* kFanKernel = R"(
#version 450
layout(local_size_x = 64) in;
layout(std430, binding = 0) readonly buffer Src { uint words[]; } src;
layout(std430, binding = 1) writeonly buffer Dst { uint indices[]; } dst;
layout(std430, binding = 2) readonly buffer Args { uint words[]; } args;
layout(std430, binding = 3) writeonly buffer OutArgs { uint words[]; } out_args;
layout(push_constant) uniform Params {
    uint base_word;   // first index's word in Src (non-indirect: firstIndex included)
    uint base_half;   // 16-bit indices: 1 when the first index is the word's upper half
    uint count;       // direct: index (or vertex) count
    uint wide;        // 1: 32-bit indices, 0: 16-bit, 2: no index buffer (vertex numbers)
    uint restart;
    uint indirect;    // counts from Args (a VkDrawIndexedIndirectCommand at args_word)
    uint args_word;
    uint capacity;    // indices the source range holds (indirect)
} p;

uint read_index(uint i) {
    if (p.wide == 2u) return i;
    if (p.wide == 1u) return src.words[p.base_word + i];
    uint h = p.base_half + i;
    uint w = src.words[p.base_word + (h >> 1)];
    return (h & 1u) != 0u ? (w >> 16) : (w & 0xFFFFu);
}

void main() {
    uint n = p.count;
    uint first = 0u;
    if (p.indirect != 0u) {
        first = args.words[p.args_word + 2u];
        n = args.words[p.args_word];
        n = first >= p.capacity ? 0u : min(n, p.capacity - first);
    }
    uint t = gl_GlobalInvocationID.x;
    if (p.indirect != 0u && t == 0u) {
        out_args.words[0] = n >= 3u ? 3u * (n - 2u) : 0u;
        out_args.words[1] = args.words[p.args_word + 1u];
        out_args.words[2] = 0u;
        out_args.words[3] = args.words[p.args_word + 3u];
        out_args.words[4] = args.words[p.args_word + 4u];
    }
    if (n < 3u || t >= n - 2u) return;
    uint pos = t + 2u;
    uint a = read_index(first + pos - 1u);
    uint b = read_index(first + pos);
    uint restart_value = p.wide == 1u ? 0xFFFFFFFFu : 0xFFFFu;
    uint start = 0u;
    bool degenerate = false;
    if (p.restart != 0u) {
        if (a == restart_value || b == restart_value) {
            degenerate = true;
        } else {
            for (uint q = pos - 1u; q-- > 0u;) {
                if (read_index(first + q) == restart_value) { start = q + 1u; break; }
            }
            if (pos - start < 2u) degenerate = true;
        }
    }
    uint c = read_index(first + start);
    if (degenerate) { a = 0u; b = 0u; c = 0u; }
    dst.indices[3u * t] = a;
    dst.indices[3u * t + 1u] = b;
    dst.indices[3u * t + 2u] = c;
}
)";

/// vkCmdDraw*IndirectCount: command i of the copy is the guest's command i
/// when i < min(count, maxDrawCount), else all zeros (no instances).
constexpr const char* kCountKernel = R"(
#version 450
layout(local_size_x = 64) in;
layout(std430, binding = 0) readonly buffer Src { uint words[]; } src;
layout(std430, binding = 1) readonly buffer Count { uint words[]; } count_buffer;
layout(std430, binding = 2) writeonly buffer Dst { uint words[]; } dst;
layout(push_constant) uniform Params {
    uint src_word;
    uint stride_words;
    uint count_word;
    uint max_draws;
    uint command_words;
} p;
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= p.max_draws) return;
    uint n = min(count_buffer.words[p.count_word], p.max_draws);
    for (uint w = 0u; w < p.command_words; ++w) {
        dst.words[i * p.command_words + w] = i < n ? src.words[p.src_word + i * p.stride_words + w] : 0u;
    }
}
)";

/// Depth-plane codecs between a Vulkan buffer's depth encoding and the float
/// storage of formats Metal lacks (spec "Depth/stencil formats" buffer
/// layout: D24 is a 24-bit unorm in the low bits of a word, D16 a 16-bit
/// unorm): 0 float -> unorm24, 1 unorm24 -> float, 2 float -> unorm16 pairs,
/// 3 unorm16 pairs -> float. Unorm conversion rounds to nearest (spec
/// "Conversion from Floating-Point to Normalized Fixed-Point").
constexpr const char* kDepthKernel = R"(
#version 450
layout(local_size_x = 64) in;
layout(std430, binding = 0) readonly buffer Src { uint words[]; } src;
layout(std430, binding = 1) writeonly buffer Dst { uint words[]; } dst;
layout(push_constant) uniform Params { uint count; uint mode; } p;
uint to_unorm(uint bits, float scale) {
    float f = clamp(uintBitsToFloat(bits), 0.0, 1.0);
    return uint(roundEven(f * scale));
}
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (p.mode == 0u) {
        if (i < p.count) dst.words[i] = to_unorm(src.words[i], 16777215.0);
    } else if (p.mode == 1u) {
        if (i < p.count) dst.words[i] = floatBitsToUint(float(src.words[i] & 0xFFFFFFu) / 16777215.0);
    } else if (p.mode == 2u) {
        if (2u * i < p.count) {
            uint lo = to_unorm(src.words[2u * i], 65535.0);
            uint hi = 2u * i + 1u < p.count ? to_unorm(src.words[2u * i + 1u], 65535.0) : 0u;
            dst.words[i] = lo | (hi << 16);
        }
    } else if (i < p.count) {
        uint w = src.words[i >> 1];
        uint v = (i & 1u) != 0u ? (w >> 16) : (w & 0xFFFFu);
        dst.words[i] = floatBitsToUint(float(v) / 65535.0);
    }
}
)";

/// Primitive assembly on the GPU for the geometry-shader emulation and for
/// adjacency topologies without a geometry shader (spec "Primitive
/// Topologies": every topology's vertex numbering; "Primitive Restart": a
/// strip or fan restarts at the index 0xFFFF / 0xFFFFFFFF, compared before
/// vertexOffset). It reads the draw's counts (from the push constants, or
/// the indirect command where the command executes) and writes, for pass A
/// and B, the header and each primitive's index positions (list_mode 0), or
/// the main primitives' vertex list behind a VkDrawIndexedIndirectCommand
/// (list_mode 1: the vertices an adjacency primitive rasterizes are its
/// second and third for lines, first, third and fifth for triangles).
constexpr const char* kAssemblyKernel = R"(
#version 450
layout(local_size_x = 64) in;
layout(std430, binding = 0) readonly buffer Src { uint words[]; } src;
layout(std430, binding = 1) buffer Asm { uint words[]; } asmb;
layout(std430, binding = 2) readonly buffer Args { uint words[]; } args;
layout(std430, binding = 3) buffer List { uint words[]; } list;
layout(push_constant) uniform Params {
    uint topology;        // VkPrimitiveTopology
    uint index_mode;      // 0 none, 1 16-bit, 2 32-bit
    uint base_byte;       // the bound index buffer's start in Src
    uint restart;
    uint indirect;
    uint args_word;
    uint count, instances, first, vertex_offset, first_instance;   // a direct draw
    uint cap_positions;   // indices the bound range holds (indexed)
    uint cap_records;     // positions x instances pass A holds
    uint cap_primitives;  // primitives (per instance) the table holds
    uint cap_threads;     // primitives x instances x invocations pass B holds
    uint invocations;
    uint list_mode;
} p;

uint vertices_of(uint t) {
    if (t == 0u) return 1u;
    if (t <= 2u) return 2u;
    if (t <= 5u) return 3u;
    if (t <= 7u) return 4u;
    return 6u;
}

uint primitives_of(uint t, uint n) {
    switch (t) {
    case 0u: return n;
    case 1u: return n / 2u;
    case 2u: return n >= 1u ? n - 1u : 0u;
    case 3u: return n / 3u;
    case 4u: case 5u: return n >= 2u ? n - 2u : 0u;
    case 6u: return n / 4u;
    case 7u: return n >= 3u ? n - 3u : 0u;
    case 8u: return n / 6u;
    default: return n >= 4u ? (n - 4u) / 2u : 0u;
    }
}

// Vertex k of primitive i (of n in its strip) as a position in the strip.
uint position_of(uint t, uint i, uint k, uint n) {
    switch (t) {
    case 0u: return i;
    case 1u: return 2u * i + k;
    case 2u: return i + k;
    case 3u: return 3u * i + k;
    case 4u: return k == 0u ? i : (k == 1u ? i + 1u + (i & 1u) : i + 2u - (i & 1u));
    case 5u: return k == 0u ? i + 1u : (k == 1u ? i + 2u : 0u);
    case 6u: return 4u * i + k;
    case 7u: return i + k;
    case 8u: return 6u * i + k;
    default: {
        uint b = 2u * i;
        uint v[6];
        if (n == 1u) { v = uint[6](0u, 1u, 2u, 5u, 4u, 3u); }
        else if (i == 0u) { v = uint[6](b, b + 1u, b + 2u, b + 6u, b + 4u, b + 3u); }
        else if (i + 1u < n && (i & 1u) != 0u) { v = uint[6](b, b + 3u, b + 4u, b + 6u, b + 2u, b - 2u); }
        else if (i + 1u < n) { v = uint[6](b, b - 2u, b + 2u, b + 6u, b + 4u, b + 3u); }
        else if ((i & 1u) != 0u) { v = uint[6](b, b + 3u, b + 4u, b + 5u, b + 2u, b - 2u); }
        else { v = uint[6](b, b - 2u, b + 2u, b + 5u, b + 4u, b + 3u); }
        return v[k];
    }
    }
}

// The vertices an adjacency primitive rasterizes (list_mode 1).
uint main_count(uint t) { return t <= 7u ? 2u : 3u; }
uint main_vertex(uint t, uint j) { return t <= 7u ? j + 1u : 2u * j; }

uint read_index(uint e) {
    uint byte = p.base_byte + e * (p.index_mode == 2u ? 4u : 2u);
    uint w = src.words[byte >> 2];
    return p.index_mode == 2u ? w : ((byte & 2u) != 0u ? (w >> 16) : (w & 0xFFFFu));
}

uint n_, inst_, first_, voff_, finst_;

void emit(uint prim, uint start, uint i, uint n) {
    uint vpp = vertices_of(p.topology);
    if (p.list_mode == 0u) {
        for (uint k = 0u; k < vpp; ++k) asmb.words[8u + prim * vpp + k] = start + position_of(p.topology, i, k, n);
        return;
    }
    uint m = main_count(p.topology);
    for (uint j = 0u; j < m; ++j) {
        uint pos = start + position_of(p.topology, i, main_vertex(p.topology, j), n);
        list.words[8u + prim * m + j] = p.index_mode != 0u ? read_index(first_ + pos) : first_ + pos;
    }
}

void header(uint prims, bool overflow) {
    if (p.list_mode == 0u) {
        asmb.words[0] = n_;
        asmb.words[1] = inst_;
        asmb.words[2] = prims;
        asmb.words[3] = first_;
        asmb.words[4] = voff_;
        asmb.words[5] = finst_;
        asmb.words[6] = overflow ? 1u : 0u;
        return;
    }
    // VkDrawIndexedIndirectCommand of the main-primitive list.
    list.words[0] = overflow ? 0u : prims * main_count(p.topology);
    list.words[1] = inst_;
    list.words[2] = 0u;
    list.words[3] = p.index_mode != 0u ? voff_ : 0u;
    list.words[4] = finst_;
}

void main() {
    if (p.indirect != 0u) {
        n_ = args.words[p.args_word];
        inst_ = args.words[p.args_word + 1u];
        first_ = args.words[p.args_word + 2u];
        voff_ = p.index_mode != 0u ? args.words[p.args_word + 3u] : 0u;
        finst_ = args.words[p.args_word + (p.index_mode != 0u ? 4u : 3u)];
    } else {
        n_ = p.count; inst_ = p.instances; first_ = p.first; voff_ = p.vertex_offset; finst_ = p.first_instance;
    }
    uint t = gl_GlobalInvocationID.x;
    // The draw must fit the buffers (the index range by valid usage).
    bool overflow = p.index_mode != 0u && (first_ > p.cap_positions || n_ > p.cap_positions - first_);
    if (p.list_mode == 0u) {
        overflow = overflow || (n_ != 0u && inst_ > p.cap_records / n_);
    }
    bool restart = p.restart != 0u && p.index_mode != 0u;
    if (!restart) {
        uint prims = primitives_of(p.topology, n_);
        overflow = overflow || prims > p.cap_primitives;
        if (p.list_mode == 0u && prims != 0u) overflow = overflow || inst_ > p.cap_threads / (prims * p.invocations);
        if (t == 0u) header(prims, overflow);
        if (overflow || t >= prims) return;
        emit(t, 0u, t, prims);
        return;
    }
    if (t != 0u) return;
    uint cut = p.index_mode == 2u ? 0xFFFFFFFFu : 0xFFFFu;
    uint prims = 0u, start = 0u;
    for (uint e = 0u; e <= n_ && !overflow; ++e) {
        if (e < n_ && read_index(first_ + e) != cut) continue;
        uint m = primitives_of(p.topology, e - start);
        for (uint i = 0u; i < m; ++i) {
            if (prims >= p.cap_primitives) { overflow = true; break; }
            emit(prims, start, i, m);
            prims += 1u;
        }
        start = e + 1u;
    }
    if (p.list_mode == 0u && prims != 0u) overflow = overflow || inst_ > p.cap_threads / (prims * p.invocations);
    header(prims, overflow);
}
)";

} // namespace

bool VulkanManager::run_depth_codec(const UploadSpan& src, const UploadSpan& dst, u32 count, u32 mode) {
    auto* kernel = helper_kernel(HelperKind::Depth);
    if (!kernel || !count) return kernel != nullptr;
    struct { u32 count, mode; } push{count, mode};
    const u32 threads = mode == 2 ? (count + 1) / 2 : count;
    ::vitreo::graphics::BackendDispatchCall dispatch{};
    dispatch.pipeline = kernel->pipeline.get();
    dispatch.threads_per_group_x = kernel->local_size;
    dispatch.group_count_x = (threads + kernel->local_size - 1) / kernel->local_size;
    dispatch.group_count_y = dispatch.group_count_z = 1;
    dispatch.buffers[kernel->buffer_index[0]] = src.buffer;
    dispatch.buffer_offsets[kernel->buffer_index[0]] = src.offset;
    dispatch.buffers[kernel->buffer_index[1]] = dst.buffer;
    dispatch.buffer_offsets[kernel->buffer_index[1]] = dst.offset;
    dispatch.constants = &push;
    dispatch.constants_size = sizeof(push);
    return m_backend->dispatch(dispatch);
}

void VulkanManager::retire_occlusion_counters(CommandBufferState_& state) {
    // Spec "Command Buffer Lifecycle": a command buffer is reset (explicitly,
    // by vkBeginCommandBuffer or with its pool) and freed only when it is not
    // pending, and queue.cpp leaves the pending state once the GPU has
    // completed the submission. A secondary command buffer's recording is
    // also run by the primaries it was recorded into, which may still be
    // pending, so its counters are left to the backend's conservative rule.
    if (!state.secondary) {
        for (const auto& counter : state.occlusion_counters) counter->retire_completed();
    }
    state.occlusion_counters.clear();
}

struct VulkanManager::DrawState {
    /// m_object_epoch when the rest was made.
    u64 epoch{0};
    /// The current subpass's attachments, and the backend pass its draws
    /// share: to the backend each is a pass of its own, begun where the last
    /// one ended.
    ::vitreo::graphics::BackendRenderPassDesc pass_desc;
    std::unique_ptr<::vitreo::graphics::BackendRenderPass> pass;
    bool pass_described{false};
    /// The bound pipeline and the pass instance it draws in: they go together.
    PipelineState* entry{nullptr};
    const RenderPassState* render_pass{nullptr};
    const FramebufferState* framebuffer{nullptr};
    /// draw_plain takes its draws, and `call` is the last of them.
    bool plain{false};
    /// The viewports and scissors leave something to rasterize to.
    bool covers{false};
    ::vitreo::graphics::BackendDrawCall call;
    std::array<std::array<float, 6>, kMaxViewports> viewports{};
    std::array<std::array<int, 4>, kMaxViewports> scissors{};
    BoundTables tables;
};

void VulkanManager::leave_subpass(CommandBufferState_& state) {
    state.draw_changes |= kSubpassChange;
    if (state.drawing) state.drawing->pass.reset();
}

void VulkanManager::reset_recording(CommandBufferState_& state) {
    retire_occlusion_counters(state);
    // A submission that is still being retired may hold it.
    if (state.recording.use_count() == 1) {
        state.recording->clear();
        keep_upload_blocks(state);
        release_hoisted(state, true);
    } else {
        state.recording = std::make_shared<Recording>();
        release_hoisted(state, false);
    }
    state.subpass_start = 0;
    state.subpass_waits = false;
    state.compute_pipeline = 0;
    state.graphics_pipeline = 0;
    state.vertex_bindings = {};
    state.vertex_bindings_set = 0;
    state.index_buffer = 0;
    state.index_offset = 0;
    state.index_type = 0;
    state.dynamic = {};
    state.push_constants = {};
    state.push_layouts = {};
    for (auto& bound : state.descriptor_sets) bound.clear();
    for (auto& bound : state.graphics_descriptor_sets) bound.clear();
    state.active_pass = false;
    leave_subpass(state);
    state.draw_changes = kEveryDrawChange;
    state.upload_blocks.clear();
    state.upload_used = 0;
    state.upload_block_reused = false;
    state.deferred.clear();
    state.completion_ops.clear();
    state.transient_tables.clear();
    state.segments.clear();
    state.ops_use_gpu = false;
    state.occlusion = {};
    state.statistics = {};
    state.has_dispatches = false;
    state.continue_pass = false;
    state.inherited_pass = state.inherited_framebuffer = 0;
    state.inherited_subpass = 0;
}

void VulkanManager::keep_upload_blocks(CommandBufferState_& state) {
    // Creating and destroying a block maps, wires and unmaps its pages: calls
    // into the kernel for every command buffer of every frame. No submission
    // holds this recording, so the GPU is done with its blocks; one that a
    // primary command buffer also holds (vkCmdExecuteCommands) is not free yet.
    std::lock_guard lock(m_spare_uploads_mutex);
    for (auto& block : state.upload_blocks) {
        if (m_spare_uploads.size() >= kSpareUploadBlocks) break;
        if (block.use_count() == 1 && block->size() == kUploadBlock) m_spare_uploads.push_back(std::move(block));
    }
}

std::shared_ptr<::vitreo::graphics::BackendHeap> VulkanManager::take_upload_block() {
    std::lock_guard lock(m_spare_uploads_mutex);
    if (m_spare_uploads.empty()) return nullptr;
    auto block = std::move(m_spare_uploads.back());
    m_spare_uploads.pop_back();
    return block;
}

std::optional<VulkanManager::UploadSpan> VulkanManager::upload(CommandBufferState_& state, usize bytes, bool zeroed) {
    bytes = (std::max<usize>(bytes, 4) + kUploadAlign - 1) & ~(kUploadAlign - 1);
    if (state.upload_blocks.empty() || state.upload_used + bytes > state.upload_blocks.back()->size()) {
        std::shared_ptr<::vitreo::graphics::BackendHeap> heap = bytes <= kUploadBlock ? take_upload_block() : nullptr;
        state.upload_block_reused = heap != nullptr;
        if (!heap) {
            ::vitreo::graphics::BackendHeapDesc desc{};
            desc.size = std::max(kUploadBlock, bytes);
            // Kernels reach a tessellated draw's words by address.
            desc.cpu_visible = desc.buffers_only = desc.always_resident = true;
            heap = m_backend->create_heap(desc);
        }
        if (!heap || !heap->host_pointer() || !heap->buffer() || !heap->buffer()->device_address()) return std::nullopt;
        state.upload_address = heap->buffer()->device_address();
        state.upload_host = static_cast<u8*>(heap->host_pointer());
        state.upload_blocks.push_back(std::move(heap));
        state.upload_used = 0;
    }
    UploadSpan span;
    span.buffer = state.upload_blocks.back()->buffer();
    span.offset = state.upload_used;
    span.address = state.upload_address + span.offset;
    span.host = state.upload_host + span.offset;
    state.upload_used += bytes;
    if (zeroed && state.upload_block_reused) std::memset(span.host, 0, bytes);
    return span;
}

VulkanManager::HelperKernel* VulkanManager::helper_kernel(HelperKind kind) {
    std::lock_guard lock(m_helpers_mutex);
    auto& kernel = m_helpers[static_cast<usize>(kind)];
    if (kernel.pipeline) return &kernel;
    const char* source = kind == HelperKind::Fan       ? kFanKernel
                         : kind == HelperKind::Count   ? kCountKernel
                         : kind == HelperKind::Depth   ? kDepthKernel
                                                       : kAssemblyKernel;
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions glsl{};
    glsl.vulkan_semantics = true;
    std::vector<u32> spirv;
    if (!::vitreo::graphics::compile_glsl_to_spirv(source, ::vitreo::graphics::ShaderStage::Compute, glsl, spirv)) return nullptr;
    ::vitreo::graphics::MslCompileOptions options{};
    ::vitreo::graphics::BackendComputePipelineDesc desc;
    const auto compiled = ::vitreo::graphics::compile_spirv_to_msl(spirv.data(), spirv.size(), ::vitreo::graphics::ShaderStage::Compute,
                                                         options, "main", &desc.compute_entry_point);
    if (!compiled.valid()) return nullptr;
    for (const auto& binding : compiled.bindings) {
        if (binding.set == 0 && binding.binding < kernel.buffer_index.size()) {
            kernel.buffer_index[binding.binding] = binding.mtl_index;
        }
    }
    desc.compute_shader_msl = compiled.msl_text();
    desc.math_mode = ::vitreo::graphics::BackendMathMode::Safe;
    kernel.pipeline = m_backend->create_compute_pipeline(desc);
    if (!kernel.pipeline || !kernel.pipeline->valid()) {
        kernel.pipeline.reset();
        return nullptr;
    }
    return &kernel;
}

// ---- Binding ---------------------------------------------------------------

bool VulkanManager::take_place(const BufferState& buffer, const VertexBinding& binding, BufferPlace& place) const {
    place.epoch = 0;
    if (!buffer.bound || !buffer.heap || !buffer.heap->buffer || binding.offset > buffer.size) return false;
    place = {binding,
             m_object_epoch,
             buffer.heap->buffer,
             buffer.bound_offset + binding.offset,
             buffer.address ? buffer.address + binding.offset : 0,
             buffer.size - binding.offset};
    return true;
}

bool VulkanManager::place_binding(u64 device, const VertexBinding& binding, u32 kind, BufferPlace& place) const {
    const auto* const record = m_shader_resources.find(binding.buffer);
    if (record != nullptr && (record->types & kind)) [[likely]] {
        if (record->device != device || binding.offset >= record->extent) return false;
        place = {binding, m_object_epoch, record->heap, record->heap_offset + binding.offset,
                 record->word + binding.offset, record->extent - binding.offset};
        return true;
    }
    // Of the other kind, unbound, or without an address; or its memory was
    // freed.
    const u32 usage = kind == kVertexBuffer ? l::buffer_vertex_usage : l::buffer_index_usage;
    const auto buffer = m_buffers.find(binding.buffer);
    if (buffer == m_buffers.end() || buffer->second.device != device || !buffer->second.bound ||
        !(buffer->second.usage & usage) || binding.offset >= buffer->second.size) return false;
    (void)take_place(buffer->second, binding, place);
    return true;
}

const VulkanManager::BufferPlace* VulkanManager::locate(const VertexBinding& binding, BufferPlace& place) const {
    if (place.epoch == m_object_epoch && place.of == binding) return &place;
    const auto buffer = m_buffers.find(binding.buffer);
    return buffer != m_buffers.end() && take_place(buffer->second, binding, place) ? &place : nullptr;
}

void VulkanManager::impl_vkCmdBindVertexBuffers(Marshaler& m) {
    // void vkCmdBindVertexBuffers(VkCommandBuffer, uint32_t firstBinding,
    //     uint32_t bindingCount, const VkBuffer*, const VkDeviceSize*)
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    const u32 first = m.arg32(1);
    const u32 count = m.arg32(2);
    const GuestAddr buffers = m.arg_ptr(3);
    const GuestAddr offsets = m.arg_ptr(4);
    // VUID-vkCmdBindVertexBuffers-firstBinding-00624/-00625.
    if (!count || first >= kMaxVertexBindings || count > kMaxVertexBindings - first || !buffers || !offsets) {
        state.recording_failed = true;
        return;
    }
    std::array<u64, kMaxVertexBindings> named, starts;
    const usize bytes = usize{count} * sizeof(u64);
    if (m.memory().read_bytes(buffers, reinterpret_cast<Byte*>(named.data()), bytes).is_err() ||
        m.memory().read_bytes(offsets, reinterpret_cast<Byte*>(starts.data()), bytes).is_err()) {
        state.recording_failed = true;
        return;
    }
    for (u32 i = 0; i < count; ++i) {
        const VertexBinding binding{named[i], starts[i]};
        const u32 slot = first + i, bit = 1u << slot;
        const bool same = (state.vertex_bindings_set & bit) && state.vertex_bindings[slot] == binding;
        BufferPlace& place = state.vertex_places[slot];
        // Found to be valid, and nothing left the tables since.
        if (same && place.epoch == m_object_epoch && place.of == binding) continue;
        // VUID-vkCmdBindVertexBuffers-pOffsets-00626 / -pBuffers-00627 / -00628.
        if (!place_binding(state.device, binding, kVertexBuffer, place)) {
            state.recording_failed = true;
            return;
        }
        if (same) continue;
        state.vertex_bindings[slot] = binding;
        state.vertex_bindings_set |= bit;
        state.draw_changes |= kVertexChange;
        state.recording->use_buffer(binding.buffer);
    }
}

void VulkanManager::impl_vkCmdBindIndexBuffer(Marshaler& m) {
    // void vkCmdBindIndexBuffer(VkCommandBuffer, VkBuffer, VkDeviceSize, VkIndexType)
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    usize index = 1;
    const u64 handle = read_handle64(m, index);
    const u64 offset = read_handle64(m, index);
    const u32 type = m.arg32(index);
    const u64 size = type == l::index_type_uint32 ? 4 : 2;
    // VUID-vkCmdBindIndexBuffer-offset-00431/-00432/-buffer-00433, -indexType-02507.
    if ((type != l::index_type_uint16 && type != l::index_type_uint32) || offset % size ||
        !place_binding(state.device, {handle, offset}, kIndexBuffer, state.index_place)) {
        state.recording_failed = true;
        return;
    }
    state.index_buffer = handle;
    state.index_offset = offset;
    state.index_type = type;
    state.recording->use_buffer(handle);
}

// ---- Dynamic state ---------------------------------------------------------

void VulkanManager::record_set_dynamic(Marshaler& m, u32 which) {
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    auto& d = state.dynamic;
    state.draw_changes |= kDynamicChange;
    const bool wide = m.cpu_is_64bit();
    const auto fail = [&] { state.recording_failed = true; };
    const auto read_float = [&](GuestAddr at) {
        const auto bits = m.memory().read_u32(at);
        return bits ? std::bit_cast<float>(bits.value()) : 0.0f;
    };
    const auto& features = m_devices.at(state.device);
    switch (which) {
    case l::dynamic_viewport:
    case l::dynamic_scissor: {
        // (cb, first, count, const VkViewport* / const VkRect2D*)
        const u32 first = m.arg32(1), count = m.arg32(2);
        const GuestAddr items = m.arg_ptr(3);
        const u32 limit = features.multi_viewport ? kMaxViewports : 1u;
        // VUID-vkCmdSetViewport-firstViewport-01223/-01224, -viewportCount-arraylength.
        if (!count || first >= limit || count > limit - first || !items) return fail();
        for (u32 i = 0; i < count; ++i) {
            if (which == l::dynamic_viewport) {
                const GuestAddr at = items + u64{i} * l::Viewport_size(wide);
                d.viewports[first + i] = {read_float(at + l::Viewport_x(wide)), read_float(at + l::Viewport_y(wide)),
                                          read_float(at + l::Viewport_width(wide)),
                                          read_float(at + l::Viewport_height(wide)),
                                          read_float(at + l::Viewport_minDepth(wide)),
                                          read_float(at + l::Viewport_maxDepth(wide))};
                d.viewports_set |= 1u << (first + i);
            } else {
                const GuestAddr at = items + u64{i} * 16;
                const auto x = m.memory().read_u32(at), y = m.memory().read_u32(at + 4);
                const auto w = m.memory().read_u32(at + 8), h = m.memory().read_u32(at + 12);
                if (!x || !y || !w || !h) return fail();
                // VUID-vkCmdSetScissor-x-00595 / -offset-00596 / -offset-00597.
                const i64 sx = static_cast<i32>(x.value()), sy = static_cast<i32>(y.value());
                if (sx < 0 || sy < 0 || sx + i64{w.value()} > INT32_MAX || sy + i64{h.value()} > INT32_MAX) {
                    return fail();
                }
                d.scissors[first + i] = {static_cast<i32>(sx), static_cast<i32>(sy), static_cast<i32>(w.value()),
                                         static_cast<i32>(h.value())};
                d.scissors_set |= 1u << (first + i);
            }
        }
        break;
    }
    case l::dynamic_line_width: {
        const float width = m.arg_f32(1);
        // VUID-vkCmdSetLineWidth-lineWidth-00788.
        if (width != 1.0f && !features.wide_lines) return fail();
        d.line_width = width;
        break;
    }
    case l::dynamic_depth_bias:
        d.depth_bias_constant = m.arg_f32(1);
        d.depth_bias_clamp = m.arg_f32(2);
        d.depth_bias_slope = m.arg_f32(3);
        // VUID-vkCmdSetDepthBias-depthBiasClamp-00790.
        if (d.depth_bias_clamp != 0.0f && !features.depth_bias_clamp) return fail();
        break;
    case l::dynamic_blend_constants: {
        const GuestAddr values = m.arg_ptr(1);
        if (!values) return fail();
        for (u32 c = 0; c < 4; ++c) d.blend_constants[c] = read_float(values + c * 4);
        break;
    }
    case l::dynamic_depth_bounds:
        d.min_depth_bounds = m.arg_f32(1);
        d.max_depth_bounds = m.arg_f32(2);
        // VUID-vkCmdSetDepthBounds-minDepthBounds-00600/-00601 (without
        // VK_EXT_depth_range_unrestricted: within [0, 1]).
        if (!(d.min_depth_bounds >= 0.0f && d.min_depth_bounds <= 1.0f && d.max_depth_bounds >= 0.0f &&
              d.max_depth_bounds <= 1.0f)) return fail();
        break;
    case l::dynamic_stencil_compare_mask:
    case l::dynamic_stencil_write_mask:
    case l::dynamic_stencil_reference: {
        // (cb, VkStencilFaceFlags faceMask, uint32_t value)
        const u32 faces = m.arg32(1), value = m.arg32(2);
        constexpr u32 front = 1, back = 2;  // VK_STENCIL_FACE_FRONT_BIT / BACK_BIT
        // VUID-vkCmdSetStencil*-faceMask-requiredbitmask / -parameter.
        if (!faces || (faces & ~(front | back))) return fail();
        u32* f = which == l::dynamic_stencil_compare_mask ? &d.front_compare
                 : which == l::dynamic_stencil_write_mask ? &d.front_write
                                                           : &d.front_reference;
        u32* b = which == l::dynamic_stencil_compare_mask ? &d.back_compare
                 : which == l::dynamic_stencil_write_mask ? &d.back_write
                                                           : &d.back_reference;
        if (faces & front) *f = value;
        if (faces & back) *b = value;
        break;
    }
    default:
        return fail();
    }
    d.set |= 1u << which;
}

void VulkanManager::impl_vkCmdSetViewport(Marshaler& m) { record_set_dynamic(m, l::dynamic_viewport); }
void VulkanManager::impl_vkCmdSetScissor(Marshaler& m) { record_set_dynamic(m, l::dynamic_scissor); }
void VulkanManager::impl_vkCmdSetLineWidth(Marshaler& m) { record_set_dynamic(m, l::dynamic_line_width); }
void VulkanManager::impl_vkCmdSetDepthBias(Marshaler& m) { record_set_dynamic(m, l::dynamic_depth_bias); }
void VulkanManager::impl_vkCmdSetBlendConstants(Marshaler& m) { record_set_dynamic(m, l::dynamic_blend_constants); }
void VulkanManager::impl_vkCmdSetDepthBounds(Marshaler& m) { record_set_dynamic(m, l::dynamic_depth_bounds); }
void VulkanManager::impl_vkCmdSetStencilCompareMask(Marshaler& m) {
    record_set_dynamic(m, l::dynamic_stencil_compare_mask);
}
void VulkanManager::impl_vkCmdSetStencilWriteMask(Marshaler& m) { record_set_dynamic(m, l::dynamic_stencil_write_mask); }
void VulkanManager::impl_vkCmdSetStencilReference(Marshaler& m) { record_set_dynamic(m, l::dynamic_stencil_reference); }

// ---- Draws -----------------------------------------------------------------

/// Whether its primitives reach the rasterizer. What is rasterized: a geometry
/// shader's output, an adjacency topology's main primitives, or the input
/// topology.
template <typename Pipeline>
static bool rasterizes(const Pipeline& pipeline) {
    const bool triangles = pipeline.topology == ::vitreo::graphics::BackendPrimitiveTopology::TriangleList ||
                           pipeline.topology == ::vitreo::graphics::BackendPrimitiveTopology::TriangleStrip;
    return !pipeline.rasterizer_discard && !(pipeline.cull_both && triangles);
}

VulkanManager::DrawState* VulkanManager::draw_state(CommandBufferState_& state) {
    if (!state.drawing) state.drawing = std::make_shared<DrawState>();
    DrawState& drawing = *state.drawing;
    if (drawing.epoch != m_object_epoch) {
        drawing.epoch = m_object_epoch;
        state.draw_changes = kEveryDrawChange;
    }
    if (!(state.draw_changes & (kSubpassChange | kPipelineChange))) return &drawing;
    const auto entry = m_pipelines.find(state.graphics_pipeline);
    if (entry == m_pipelines.end() || !entry->second.graphics) return nullptr;
    const auto& pipeline = *entry->second.graphics;
    const auto pass = m_render_passes.find(state.pass.pass);
    const auto pipeline_pass = m_render_passes.find(pipeline.render_pass);
    const auto fb = m_framebuffers.find(state.pass.framebuffer);
    // VUID-vkCmdDraw-renderPass-02684 / -subpass-02685: inside a render
    // pass compatible with the pipeline's, in its subpass.
    if (!state.active_pass || pass == m_render_passes.end() || pipeline_pass == m_render_passes.end() ||
        fb == m_framebuffers.end() || !pass->second.compatible(pipeline_pass->second) ||
        pipeline.subpass != state.pass.subpass) return nullptr;
    drawing.entry = &entry->second;
    drawing.render_pass = &pass->second;
    drawing.framebuffer = &fb->second;
    if (state.draw_changes & kSubpassChange) drawing.pass_described = false;
    drawing.plain = !pipeline.geometry && !pipeline.tessellation && !pipeline.adjacency_list && !pipeline.view_mask &&
                    pipeline.depth_bounds_set == ~0u && pipeline.vk_topology != l::topology_triangle_fan &&
                    rasterizes(pipeline);
    state.draw_changes = kEveryDrawChange & ~(kSubpassChange | kPipelineChange);
    return &drawing;
}

bool VulkanManager::draw_once(CommandBufferState_& state, const DrawParams& params) {
    DrawState* const drawing = draw_state(state);
    // Not in a subpass begun for secondary command buffers either.
    if (!drawing || !state.active_pass || state.pass.secondary_contents != params.from_secondary) {
        return refuse_draw(__LINE__);
    }
    const bool direct = params.indirect == nullptr;
    if (direct && (!params.count || !params.instances)) return true;  // draws nothing
    if (drawing->plain && !state.statistics.tally) return draw_plain(state, *drawing, params);
    const auto& pipeline = *drawing->entry->graphics;
    // An active pipeline-statistics query counts the draw before anything
    // below skips it (statistics.cpp).
    if (state.statistics.tally && !count_draw_statistics(state, pipeline, params)) return refuse_draw(__LINE__);
    // Tessellation and geometry shaders still run for a statistics query
    // counting them when nothing is rasterized.
    const u32 counted = (pipeline.geometry ? l::statistic_gs_invocations | l::statistic_gs_primitives : 0u) |
                        (pipeline.tessellation ? l::statistic_tcs_patches | l::statistic_tes_invocations : 0u);
    const bool counting = state.statistics.tally && (state.statistics.mask & counted) != 0;
    bool rasterize = rasterizes(pipeline);
    if (!rasterize && !counting) return true;

    ::vitreo::graphics::BackendDrawCall call{};
    if (!set_fixed_state(state, *drawing, call)) {
        if (!counting) return true;
        rasterize = false;
    }
    const auto* const pass_desc = draw_pass(state, pipeline.samples);
    if (!pass_desc) return refuse_draw(__LINE__);
    if (!apply_draw_depth_stencil(state, pipeline, *drawing->render_pass, call) ||
        !bind_draw_sets(state, *drawing, call) || !bind_draw_vertices(state, pipeline, call)) return false;

    if (pipeline.tessellation) return draw_tessellation(state, *drawing->entry, params, *pass_desc, call, rasterize);
    if (pipeline.geometry || pipeline.adjacency_list) {
        return draw_geometry(state, *drawing->entry, params, *pass_desc, call, rasterize);
    }
    if (const auto done = set_draw_indices(state, pipeline, params, direct, call)) return *done;

    return submit_draw(state, *drawing->entry, *pass_desc, call);
}

bool VulkanManager::draw_plain(CommandBufferState_& state, DrawState& drawing, const DrawParams& params) {
    const auto& pipeline = *drawing.entry->graphics;
    auto& call = drawing.call;
    auto& changes = state.draw_changes;
    if (changes & kDynamicChange) {
        call.resources_in_tables = true;
        drawing.covers = set_fixed_state(state, drawing, call);
        if (drawing.covers && !apply_draw_depth_stencil(state, pipeline, *drawing.render_pass, call)) return false;
        changes &= ~kDynamicChange;
    }
    if (!drawing.covers) return true;
    const auto* const pass_desc = draw_pass(state, pipeline.samples);
    if (!pass_desc) return refuse_draw(__LINE__);
    if (changes & kSetsChange) {
        if (!bind_draw_sets(state, drawing, call)) return false;
        changes &= ~kSetsChange;
    } else {
        // A set updated after it was bound invalidates the command buffer.
        for (u32 left = drawing.tables.sets; left != 0; left &= left - 1) {
            const auto& bound = state.graphics_descriptor_sets[static_cast<u32>(std::countr_zero(left))];
            if (bound.set->handle() != bound.handle || bound.generation != bound.set->generation) {
                return refuse_draw(__LINE__);
            }
        }
    }
    if (changes & kVertexChange) {
        if (!bind_draw_vertices(state, pipeline, call)) return false;
        changes &= ~kVertexChange;
    }
    const bool direct = params.indirect == nullptr;
    // Whichever kind the last draw was, nothing of it stays.
    call.vertex_count = call.first_vertex = 0;
    call.index_buffer = nullptr;
    call.index_buffer_offset = 0;
    call.index_count = 0;
    call.base_vertex = 0;
    call.indirect = {};
    if (const auto done = set_draw_indices(state, pipeline, params, direct, call)) return *done;
    return submit_draw(state, *drawing.entry, *pass_desc, call);
}

bool VulkanManager::set_fixed_state(const CommandBufferState_& state, DrawState& drawing,
                                    ::vitreo::graphics::BackendDrawCall& call) {
    const auto& pipeline = *drawing.entry->graphics;
    const auto& fb = *drawing.framebuffer;
    call.pipeline = pipeline.pipeline.get();
    call.topology = pipeline.topology;
    // Spec "Synchronization and Cache Control": a shader write is visible to
    // a later INDIRECT_COMMAND_READ only through a memory dependency
    // (vkCmdPipelineBarrier, or a subpass dependency, which the end of a
    // render pass records as a barrier).
    call.writes_ordered_by_barriers = true;
    call.binds_samplers = false;  // they are in the descriptor sets
    const auto dyn = [&](u32 which) { return (pipeline.dynamic_states & (1u << which)) != 0; };
    const auto& d = state.dynamic;

    // Viewports and scissors, the scissors clamped to the framebuffer
    // (Metal requires a scissor inside the attachments; pixels outside the
    // framebuffer are never written in Vulkan either).
    const u32 vp_count = pipeline.viewport_count;
    auto& viewports = drawing.viewports;
    auto& scissors = drawing.scissors;
    bool any_area = false;
    for (u32 i = 0; i < vp_count; ++i) {
        viewports[i] = dyn(l::dynamic_viewport) ? d.viewports[i] : pipeline.viewports[i];
        const auto& s = dyn(l::dynamic_scissor) ? d.scissors[i] : pipeline.scissors[i];
        const i64 left = std::clamp<i64>(s[0], 0, fb.width);
        const i64 top = std::clamp<i64>(s[1], 0, fb.height);
        const i64 right = std::clamp<i64>(i64{s[0]} + s[2], 0, fb.width);
        const i64 bottom = std::clamp<i64>(i64{s[1]} + s[3], 0, fb.height);
        scissors[i] = {static_cast<int>(left), static_cast<int>(top), static_cast<int>(std::max(left, right)),
                       static_cast<int>(std::max(top, bottom))};
        if (right > left && bottom > top) any_area = true;
    }
    if (!any_area) return false;
    call.scissor_enabled = true;
    if (vp_count == 1) {
        call.viewport = viewports[0];
        call.scissor = scissors[0];
        call.viewports = nullptr;
        call.scissors = nullptr;
        call.viewport_count = 0;
    } else {
        call.viewports = viewports.data();
        call.scissors = scissors.data();
        call.viewport_count = vp_count;
    }

    // Rasterization.
    call.cull_mode = pipeline.cull;
    call.fill_mode = pipeline.fill;
    call.front_counter_clockwise = pipeline.front_counter_clockwise;
    call.depth_clip_enabled = !pipeline.depth_clamp;
    const bool dynamic_bias = dyn(l::dynamic_depth_bias);
    call.depth_bias = !pipeline.depth_bias ? 0.0f : dynamic_bias ? d.depth_bias_constant : pipeline.depth_bias_constant;
    call.depth_bias_clamp = !pipeline.depth_bias ? 0.0f : dynamic_bias ? d.depth_bias_clamp : pipeline.depth_bias_clamp;
    call.depth_bias_slope_scale =
        !pipeline.depth_bias ? 0.0f : dynamic_bias ? d.depth_bias_slope : pipeline.depth_bias_slope;
    call.blend_color = dyn(l::dynamic_blend_constants) ? d.blend_constants : pipeline.blend_constants;

    call.vertex_constants = pipeline.vertex_push ? state.push_constants.data() : nullptr;
    call.vertex_constants_size = pipeline.vertex_push ? state.push_constants.size() : 0;
    call.fragment_constants = pipeline.fragment_push ? state.push_constants.data() : nullptr;
    call.fragment_constants_size = pipeline.fragment_push ? state.push_constants.size() : 0;
    return true;
}

bool VulkanManager::apply_draw_depth_stencil(const CommandBufferState_& state, const GraphicsPipelineState& pipeline,
                                             const RenderPassState& pass, ::vitreo::graphics::BackendDrawCall& call) {
    // Tests apply only to the aspects the attachment has (spec "Depth Test",
    // "Stencil Test": no attachment of that aspect, the test passes and
    // nothing is written).
    ::vitreo::graphics::apply_depth_stencil_desc(call, {});
    call.separate_back_stencil_masks = false;
    call.back_stencil_read_mask = call.back_stencil_write_mask = 0xFF;
    call.stencil_reference = 0;
    if (!pipeline.has_depth_stencil) return true;
    const auto dyn = [&](u32 which) { return (pipeline.dynamic_states & (1u << which)) != 0; };
    const auto& d = state.dynamic;
    const auto& sub = pass.subpasses[state.pass.subpass];
    const auto* format = vf::find(pass.attachments[sub.depth.attachment].format);
    if (!format) return refuse_draw(__LINE__);
    const bool depth = vf::has_depth(*format), stencil = vf::has_stencil(*format);
    call.depth_test_enabled = depth && pipeline.depth_test;
    call.depth_write_enabled = depth && pipeline.depth_test && pipeline.depth_write;
    call.depth_compare = pipeline.depth_compare;
    if (stencil && pipeline.stencil_test) {
        call.stencil_test_enabled = true;
        call.front_stencil = pipeline.front.ops;
        call.back_stencil = pipeline.back.ops;
        const u32 fc = dyn(l::dynamic_stencil_compare_mask) ? d.front_compare : pipeline.front.compare_mask;
        const u32 bc = dyn(l::dynamic_stencil_compare_mask) ? d.back_compare : pipeline.back.compare_mask;
        const u32 fw = dyn(l::dynamic_stencil_write_mask) ? d.front_write : pipeline.front.write_mask;
        const u32 bw = dyn(l::dynamic_stencil_write_mask) ? d.back_write : pipeline.back.write_mask;
        const u32 fr = dyn(l::dynamic_stencil_reference) ? d.front_reference : pipeline.front.reference;
        const u32 br = dyn(l::dynamic_stencil_reference) ? d.back_reference : pipeline.back.reference;
        call.stencil_read_mask = static_cast<u8>(fc);
        call.stencil_write_mask = static_cast<u8>(fw);
        call.separate_back_stencil_masks = true;
        call.back_stencil_read_mask = static_cast<u8>(bc);
        call.back_stencil_write_mask = static_cast<u8>(bw);
        call.stencil_reference = ::vitreo::graphics::kSeparateStencilReference | (fr & 0xFFu) | ((br & 0xFFu) << 8);
    }
    return true;
}

bool VulkanManager::bind_draw_sets(CommandBufferState_& state, DrawState& drawing,
                                   ::vitreo::graphics::BackendDrawCall& call) {
    auto& tables = drawing.tables;
    if (!bound_tables(state, true, *drawing.entry->layout, drawing.entry->used_sets, tables)) return refuse_draw(__LINE__);
    call.vertex_descriptor_tables = tables.tables;
    call.fragment_descriptor_tables = tables.tables;
    constexpr usize kOffsets = ::vitreo::graphics::BACKEND_VULKAN_DYNAMIC_OFFSETS_SRV_SLOT;
    UploadSpan offsets;
    if (const usize bytes = tables.dynamic_offsets.size() * sizeof(u32)) {
        const auto span = upload(state, bytes);
        if (!span) return refuse_draw(__LINE__);
        std::memcpy(span->host, tables.dynamic_offsets.data(), bytes);
        offsets = *span;
    }
    call.vertex_srv_buffers[kOffsets] = call.fragment_srv_buffers[kOffsets] = offsets.buffer;
    call.vertex_srv_buffer_offsets[kOffsets] = call.fragment_srv_buffer_offsets[kOffsets] = offsets.offset;
    return true;
}

bool VulkanManager::pull_vertices(CommandBufferState_& state,
                                  std::span<const ::vitreo::graphics::VertexPullBindingUse> bindings, u64* slots,
                                  u32* words, u64 readable, const ::vitreo::graphics::BackendBuffer** heaps) {
    for (usize id = 0; id < bindings.size(); ++id) {
        const u32 binding = bindings[id].binding;
        // VUID-vkCmdDraw-None-04007: every binding the pipeline reads is bound.
        if (!(state.vertex_bindings_set & (1u << binding))) return refuse_draw(__LINE__);
        const auto* const place = locate(state.vertex_bindings[binding], state.vertex_places[binding]);
        if (!place || !place->address) return refuse_draw(__LINE__);
        const auto slot = ::vitreo::graphics::vertex_pull_slot(bindings[id], place->address, place->bytes, readable);
        slots[id] = slot.address;
        words[2 * binding] = slot.bias;
        words[2 * binding + 1] = slot.indices;
        if (heaps) heaps[id] = place->heap;
    }
    return true;
}

bool VulkanManager::bind_draw_vertices(CommandBufferState_& state, const GraphicsPipelineState& pipeline,
                                       ::vitreo::graphics::BackendDrawCall& call) {
    call.vertex_buffers = {};
    call.vertex_pull_table = nullptr;
    call.vertex_pull_table_offset = 0;
    if (pipeline.pull_bindings.empty()) return true;
    // Vertex pull table: addresses, then the params address and (unused)
    // buffer-size slot; the params words, two for each binding up to the last
    // one used, follow the table.
    const usize used = pipeline.pull_bindings.size();
    const usize table_bytes = (used + 2) * sizeof(u64);
    const usize params_bytes = ::vitreo::graphics::vertex_pull_param_words(pipeline.pull_bindings) * sizeof(u32);
    const auto span = upload(state, table_bytes + params_bytes);
    if (!span) return refuse_draw(__LINE__);
    auto* table = reinterpret_cast<u64*>(span->host);
    auto* words = reinterpret_cast<u32*>(span->host + table_bytes);
    std::memset(words, 0, params_bytes);
    static_assert(3 * sizeof(u64) + 2 * sizeof(u32) >= ::vitreo::graphics::VertexPullSlot::kReadableBytes);
    if (!pull_vertices(state, pipeline.pull_bindings, table, words, span->address, call.vertex_buffers.data())) {
        return false;
    }
    table[used] = span->address + table_bytes;
    table[used + 1] = span->address + table_bytes;
    call.vertex_pull_table = span->buffer;
    call.vertex_pull_table_offset = span->offset;
    return true;
}

std::optional<bool> VulkanManager::set_draw_indices(CommandBufferState_& state, const GraphicsPipelineState& pipeline,
                                                    const DrawParams& params, bool direct,
                                                    ::vitreo::graphics::BackendDrawCall& call) {
    // Counts, indices, fans.
    const bool fan = pipeline.vk_topology == l::topology_triangle_fan;
    const ::vitreo::graphics::BackendBuffer* index_heap = nullptr;
    u64 index_base = 0;  // byte offset of the bound index buffer's start in its heap
    u64 index_range = 0;
    if (params.indexed) {
        const auto* const place = locate({state.index_buffer, state.index_offset}, state.index_place);
        if (!place) return refuse_draw(__LINE__);
        index_heap = place->heap;
        index_base = place->heap_offset;
        index_range = place->bytes;
    }
    const u64 index_size = state.index_type == l::index_type_uint32 ? 4 : 2;
    call.instance_count = params.instances;
    call.first_instance = params.first_instance;
    if (!fan) {
        if (params.indexed) {
            call.index_buffer = index_heap;
            call.index_32bit = state.index_type == l::index_type_uint32;
            call.index_buffer_offset = index_base + (direct ? u64{params.first} * index_size : 0);
            call.index_count = params.count;
            call.base_vertex = params.vertex_offset;
        } else {
            call.vertex_count = params.count;
            call.first_vertex = params.first;
        }
        if (!direct) call.indirect = {params.indirect, params.indirect_offset};
    } else if (!params.indexed && direct) {
        // CPU-generated list: triangle i = (i+1, i+2, 0) relative to firstVertex.
        if (params.count < 3) return true;
        const u64 triangles_count = params.count - 2;
        const auto span = upload(state, triangles_count * 3 * sizeof(u32));
        if (!span) return refuse_draw(__LINE__);
        auto* out = reinterpret_cast<u32*>(span->host);
        for (u32 t = 0; t < triangles_count; ++t) {
            out[3 * t] = t + 1;
            out[3 * t + 1] = t + 2;
            out[3 * t + 2] = 0;
        }
        call.topology = ::vitreo::graphics::BackendPrimitiveTopology::TriangleList;
        call.index_buffer = span->buffer;
        call.index_32bit = true;
        call.index_buffer_offset = span->offset;
        call.index_count = static_cast<u32>(triangles_count * 3);
        call.base_vertex = static_cast<i32>(params.first);
    } else {
        if (!params.indexed) {
            // The vertex count of an indirect non-indexed fan bounds no
            // buffer this command can size the generated list from.
            warn_once("vkCmdDrawIndirect: VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN");
            return refuse_draw(__LINE__);
        }
        auto* kernel = helper_kernel(HelperKind::Fan);
        if (!kernel) return refuse_draw(__LINE__);
        const u64 capacity = direct ? params.count : index_range / index_size;
        if (capacity < 3) return true;
        const u64 first_byte = index_base + (direct ? u64{params.first} * index_size : 0);
        const auto out_indices = upload(state, (capacity - 2) * 3 * sizeof(u32));
        const auto out_args = upload(state, l::DrawIndexedIndirectCommand_size(false));
        if (!out_indices || !out_args || first_byte / 4 > 0xFFFFFFFFull || capacity > 0xFFFFFFFFull) return refuse_draw(__LINE__);
        struct {
            u32 base_word, base_half, count, wide, restart, indirect, args_word, capacity;
        } push{static_cast<u32>(first_byte / 4), static_cast<u32>((first_byte % 4) / 2), params.count,
               index_size == 4 ? 1u : 0u, pipeline.primitive_restart ? 1u : 0u, direct ? 0u : 1u,
               static_cast<u32>(params.indirect_offset / 4), static_cast<u32>(capacity)};
        if (!direct && params.indirect_offset % 4) return refuse_draw(__LINE__);
        ::vitreo::graphics::BackendDispatchCall dispatch{};
        dispatch.pipeline = kernel->pipeline.get();
        dispatch.threads_per_group_x = kernel->local_size;
        dispatch.group_count_x = static_cast<unsigned>((capacity - 2 + kernel->local_size - 1) / kernel->local_size);
        dispatch.group_count_y = dispatch.group_count_z = 1;
        dispatch.buffers[kernel->buffer_index[0]] = index_heap;
        dispatch.buffers[kernel->buffer_index[1]] = out_indices->buffer;
        dispatch.buffer_offsets[kernel->buffer_index[1]] = out_indices->offset;
        dispatch.buffers[kernel->buffer_index[2]] = direct ? out_args->buffer : params.indirect;
        dispatch.buffers[kernel->buffer_index[3]] = out_args->buffer;
        dispatch.buffer_offsets[kernel->buffer_index[3]] = out_args->offset;
        dispatch.constants = &push;
        dispatch.constants_size = sizeof(push);
        if (!m_backend->dispatch(dispatch)) return refuse_draw(__LINE__);
        call.topology = ::vitreo::graphics::BackendPrimitiveTopology::TriangleList;
        call.index_buffer = out_indices->buffer;
        call.index_32bit = true;
        call.index_buffer_offset = out_indices->offset;
        if (direct) {
            call.index_count = static_cast<u32>((capacity - 2) * 3);
            call.base_vertex = params.vertex_offset;
        } else {
            call.indirect = {out_args->buffer, out_args->offset};
        }
    }
    return std::nullopt;
}

// ---- Geometry shaders and adjacency topologies ---------------------------

namespace {

/// Vertices per primitive and primitives of n vertices (spec "Primitive
/// Topologies"); the assembly kernel's own tables, for sizing.
u32 topology_vertices(u32 t) { return t == 0 ? 1 : t <= 2 ? 2 : t <= 5 ? 3 : t <= 7 ? 4 : 6; }
u64 topology_primitives(u32 t, u64 n) {
    switch (t) {
    case 0: return n;
    case 1: return n / 2;
    case 2: return n >= 1 ? n - 1 : 0;
    case 3: return n / 3;
    case 4: case 5: return n >= 2 ? n - 2 : 0;
    case 6: return n / 4;
    case 7: return n >= 3 ? n - 3 : 0;
    case 8: return n / 6;
    default: return n >= 4 ? (n - 4) / 2 : 0;
    }
}

/// What an indirect geometry draw's buffers are sized for: the counts are
/// the GPU's, so they hold this much and the assembly kernel draws nothing
/// of a draw past it.
constexpr u64 kIndirectGeometryBytes = u64{64} << 20;
/// The most one draw's expansion may take.
constexpr u64 kGeometryDrawBytes = u64{512} << 20;

} // namespace

bool VulkanManager::draw_geometry(CommandBufferState_& state, PipelineState& entry, const DrawParams& params,
                                  const ::vitreo::graphics::BackendRenderPassDesc& pass_desc,
                                  ::vitreo::graphics::BackendDrawCall& call, bool rasterize) {
    namespace g = ::vitreo::graphics;
    const auto& pipeline = *entry.graphics;
    const auto* gs = pipeline.geometry.get();
    const bool direct = params.indirect == nullptr;
    const u32 topology = pipeline.vk_topology;
    const u32 vpp = topology_vertices(topology);
    auto* assembly_kernel = helper_kernel(HelperKind::Assembly);
    if (!assembly_kernel) return refuse_draw(__LINE__);

    // The bound index buffer.
    const g::BackendBuffer* index_heap = nullptr;
    u64 index_address = 0, index_elements = 0;
    const u32 index_size = state.index_type == l::index_type_uint32 ? 4 : 2;
    if (params.indexed) {
        const auto buffer = m_buffers.find(state.index_buffer);
        if (!state.index_buffer || buffer == m_buffers.end() || !buffer->second.bound) return refuse_draw(__LINE__);
        const auto memory = m_allocations.find(buffer->second.bound_memory);
        if (memory == m_allocations.end() || !memory->second.heap || !memory->second.heap->buffer() ||
            !memory->second.heap->buffer()->device_address()) return refuse_draw(__LINE__);
        index_heap = memory->second.heap->buffer();
        index_address = index_heap->device_address() + buffer->second.bound_offset + state.index_offset;
        index_elements = (buffer->second.size - state.index_offset) / index_size;
    }

    // Capacities: a direct draw's exact counts; an indirect draw's budget.
    const u32 invocations = gs ? gs->info.invocations : 1;
    const u64 record_bytes = gs ? u64{gs->records.words()} * 4 : 0;
    const u32 max_vertices = gs ? gs->info.max_vertices : 0;
    const u32 per_invocation = gs ? gs->info.indices_per_invocation() : 0;
    const u32 main_vertices = topology <= l::topology_line_strip_adjacency ? 2 : 3;
    u64 cap_positions = params.indexed ? index_elements : 0;
    u64 cap_records = 0, cap_primitives = 0, cap_threads = 0;
    if (direct) {
        cap_primitives = topology_primitives(topology, params.count);
        cap_records = u64{params.count} * params.instances;
        cap_threads = cap_primitives * params.instances * invocations;
        if (!params.indexed) cap_positions = params.count;
    } else {
        const u64 per_thread = u64{max_vertices} * record_bytes + u64{per_invocation} * 4;
        cap_records = gs ? kIndirectGeometryBytes / record_bytes : 0;
        cap_primitives = params.indexed ? topology_primitives(topology, index_elements)
                                        : (gs ? cap_records : kIndirectGeometryBytes / (u64{main_vertices} * 4));
        cap_threads = gs ? kIndirectGeometryBytes / std::max<u64>(per_thread, 1) : 0;
        if (gs) {
            warn_once("vkCmdDraw*Indirect with a geometry shader: a draw larger than the " +
                      std::to_string(kIndirectGeometryBytes >> 20) + " MiB expansion budget draws nothing");
        }
    }
    cap_primitives = std::min<u64>(cap_primitives, 0xFFFFFFFFull);
    if (direct && !cap_primitives) return true;
    // The bytes this draw takes.
    const u64 assembly_bytes = (u64{g::kGsHeadWords} + cap_primitives * vpp) * 4;
    const u64 list_bytes = gs ? 0 : (8 + cap_primitives * main_vertices) * 4;
    const u64 records_in_bytes = cap_records * record_bytes;
    const u64 records_out_bytes = gs ? (1 + cap_threads * max_vertices) * record_bytes : 0;
    const u64 indices_bytes = cap_threads * per_invocation * 4;
    if (assembly_bytes + list_bytes + records_in_bytes + records_out_bytes + indices_bytes > kGeometryDrawBytes ||
        cap_threads > 0xFFFFFFFFull || cap_records > 0xFFFFFFFFull) {
        warn_once("vkCmdDraw* with a geometry shader or adjacency topology: a draw past the " +
                  std::to_string(kGeometryDrawBytes >> 20) + " MiB expansion limit");
        return refuse_draw(__LINE__);
    }
    // Zeroed: an index slot no primitive writes names record 0.
    const auto span = [&](u64 bytes) { return upload(state, static_cast<usize>(std::max<u64>(bytes, 16)), true); };
    const auto assembly = span(gs ? assembly_bytes : 32);
    const auto list = span(list_bytes);
    if (!assembly || !list) return refuse_draw(__LINE__);

    // The kernels run the draw's vertex and geometry stages: what the guest
    // made those wait for, they wait for.
    using Device = g::GraphicsBackendDevice;
    m_backend->stage_barrier(Device::kStageVertex, Device::kStageCompute);

    // Assembly.
    struct {
        u32 topology, index_mode, base_byte, restart, indirect, args_word;
        u32 count, instances, first, vertex_offset, first_instance;
        u32 cap_positions, cap_records, cap_primitives, cap_threads, invocations, list_mode;
    } push{};
    const u64 index_aligned = index_address & ~u64{3};
    push.topology = topology;
    push.index_mode = params.indexed ? (index_size == 4 ? 2u : 1u) : 0u;
    push.base_byte = static_cast<u32>(index_address - index_aligned);
    push.restart = pipeline.primitive_restart ? 1u : 0u;
    push.indirect = direct ? 0u : 1u;
    push.count = params.count;
    push.instances = params.instances;
    push.first = params.first;
    push.vertex_offset = static_cast<u32>(params.vertex_offset);
    push.first_instance = params.first_instance;
    push.cap_positions = static_cast<u32>(std::min<u64>(cap_positions, 0xFFFFFFFFull));
    push.cap_records = static_cast<u32>(cap_records);
    push.cap_primitives = static_cast<u32>(cap_primitives);
    push.cap_threads = static_cast<u32>(cap_threads);
    push.invocations = invocations;
    push.list_mode = gs ? 0u : 1u;
    const g::BackendBuffer* args_buffer = assembly->buffer;
    u64 args_offset = 0;
    if (!direct) {
        if (params.indirect_offset % 4) return refuse_draw(__LINE__);
        args_buffer = params.indirect;
        args_offset = params.indirect_offset & ~u64{15};
        push.args_word = static_cast<u32>((params.indirect_offset - args_offset) / 4);
    }
    {
        g::BackendDispatchCall dispatch{};
        dispatch.pipeline = assembly_kernel->pipeline.get();
        dispatch.threads_per_group_x = assembly_kernel->local_size;
        const bool serial = pipeline.primitive_restart && params.indexed;
        dispatch.group_count_x = serial ? 1u
                                        : static_cast<u32>(std::max<u64>(1, (cap_primitives + assembly_kernel->local_size - 1) /
                                                                                assembly_kernel->local_size));
        dispatch.group_count_y = dispatch.group_count_z = 1;
        // The index data at its 16-byte-aligned base (Metal buffer offsets).
        dispatch.buffers[assembly_kernel->buffer_index[0]] = index_heap ? index_heap : assembly->buffer;
        if (index_heap) {
            const u64 offset_in_heap = index_aligned - index_heap->device_address();
            dispatch.buffer_offsets[assembly_kernel->buffer_index[0]] = offset_in_heap & ~u64{15};
            push.base_byte += static_cast<u32>(offset_in_heap & 15);
        }
        dispatch.buffers[assembly_kernel->buffer_index[1]] = assembly->buffer;
        dispatch.buffer_offsets[assembly_kernel->buffer_index[1]] = assembly->offset;
        dispatch.buffers[assembly_kernel->buffer_index[2]] = args_buffer;
        dispatch.buffer_offsets[assembly_kernel->buffer_index[2]] = direct ? assembly->offset : args_offset;
        dispatch.buffers[assembly_kernel->buffer_index[3]] = list->buffer;
        dispatch.buffer_offsets[assembly_kernel->buffer_index[3]] = list->offset;
        dispatch.constants = &push;
        dispatch.constants_size = sizeof(push);
        if (!m_backend->dispatch(dispatch)) return refuse_draw(__LINE__);
    }

    if (!gs) {
        // An adjacency topology without a geometry shader: the main
        // primitives' list, drawn from the command the kernel wrote.
        call.topology = pipeline.topology;
        call.index_buffer = list->buffer;
        call.index_32bit = true;
        call.index_buffer_offset = list->offset + 32;
        call.indirect = {list->buffer, list->offset};
        return submit_draw(state, entry, pass_desc, call);
    }

    // Passes A and B: compute over the draw's records.
    const auto records_in = span(records_in_bytes);
    const auto records_out = span(records_out_bytes);
    const auto indices = span(indices_bytes);
    const auto params_a = span(g::kGsParamWords * 4);
    const auto params_b = span(g::kGsParamWords * 4);
    // A statistics query counting this draw: pass B adds to its record.
    const auto& tally = state.statistics.tally;
    const g::BackendBuffer* record = tally && tally->geometry_record ? tally->geometry_record->buffer() : nullptr;
    const auto scratch = span(16);  // the size slot, and the record when nothing counts
    if (!records_in || !records_out || !indices || !params_a || !params_b || !scratch) return refuse_draw(__LINE__);
    const u64 record_address = record ? record->device_address() : scratch->address;
    // Record 0 of the output is the dead vertex every unused index slot
    // names: x = 2w lies outside the clip volume whatever the depth clamp.
    std::memset(records_out->host, 0, static_cast<usize>(record_bytes));
    const float dead[4] = {2.0f, 0.0f, 0.0f, 1.0f};
    std::memcpy(records_out->host + gs->records.position_slot() * 16, dead, sizeof(dead));
    auto* pa = reinterpret_cast<u32*>(params_a->host);
    auto* pb = reinterpret_cast<u32*>(params_b->host);
    std::memset(pa, 0, g::kGsParamWords * 4);
    std::memset(pb, 0, g::kGsParamWords * 4);
    pa[g::kGsParamIndexed] = params.indexed ? 1u : 0u;
    pa[g::kGsParamIndex32] = index_size == 4 ? 1u : 0u;
    pa[g::kGsParamIndexBias] = static_cast<u32>(index_address - index_aligned);
    pa[g::kGsParamRestart] = pipeline.primitive_restart ? 1u : 0u;
    pa[g::kGsParamDrawIndex] = params.draw_index;
    pa[g::kGsParamThreads] = static_cast<u32>(cap_records);
    pb[g::kGsParamThreads] = static_cast<u32>(cap_threads);
    pb[g::kGsParamStatistics] = record ? (g::kGsStatisticsCount | (rasterize ? g::kGsStatisticsClipping : 0u)) : 0u;

    // The guest's descriptor sets, dynamic offsets and push constants, as
    // the draw has them.
    const auto prepare = [&](g::BackendDispatchCall& dispatch, bool push_constants) {
        dispatch.descriptor_tables = call.vertex_descriptor_tables;
        const auto slot = g::BACKEND_VULKAN_DYNAMIC_OFFSETS_SRV_SLOT;
        if (call.vertex_srv_buffers[slot]) {
            dispatch.buffers[g::BACKEND_VULKAN_DYNAMIC_OFFSETS_BUFFER_INDEX] = call.vertex_srv_buffers[slot];
            dispatch.buffer_offsets[g::BACKEND_VULKAN_DYNAMIC_OFFSETS_BUFFER_INDEX] = call.vertex_srv_buffer_offsets[slot];
        }
        if (push_constants) {
            dispatch.constants = state.push_constants.data();
            dispatch.constants_size = state.push_constants.size();
        }
        dispatch.threads_per_group_x = g::kGsKernelLocalSize;
        dispatch.group_count_y = dispatch.group_count_z = 1;
    };
    // A kernel's table of addresses at BACKEND_VERTEX_BUFFER_BASE, with
    // every buffer it names bound after it for residency.
    const auto bind_table = [&](g::BackendDispatchCall& dispatch, const std::vector<u64>& addresses,
                                const std::vector<const g::BackendBuffer*>& resident) {
        const auto table = span((addresses.size() + 1) * sizeof(u64));
        if (!table) return false;
        auto* slots = reinterpret_cast<u64*>(table->host);
        for (usize i = 0; i < addresses.size(); ++i) slots[i] = addresses[i];
        slots[addresses.size()] = scratch->address;  // the (unread) size slot
        dispatch.buffers[g::BACKEND_VERTEX_BUFFER_BASE] = table->buffer;
        dispatch.buffer_offsets[g::BACKEND_VERTEX_BUFFER_BASE] = table->offset;
        unsigned next = g::BACKEND_VERTEX_BUFFER_BASE + 1;
        std::vector<const g::BackendBuffer*> bound;
        for (const auto* buffer : resident) {
            if (!buffer || std::ranges::find(bound, buffer) != bound.end()) continue;
            if (next >= g::BACKEND_MAX_COMPUTE_BUFFERS) break;
            if (next == g::BACKEND_VULKAN_DYNAMIC_OFFSETS_BUFFER_INDEX) ++next;
            dispatch.buffers[next++] = buffer;
            bound.push_back(buffer);
        }
        return true;
    };

    // Pass A: the vertex pull table, then the kernel's buffers.
    {
        g::BackendDispatchCall dispatch{};
        dispatch.pipeline = gs->vertex_kernel.get();
        prepare(dispatch, gs->vertex_push);
        dispatch.group_count_x = static_cast<u32>((cap_records + g::kGsKernelLocalSize - 1) / g::kGsKernelLocalSize);
        const auto pull_params = span(kMaxVertexBindings * 2 * sizeof(u32));
        if (!pull_params) return refuse_draw(__LINE__);
        auto* words = reinterpret_cast<u32*>(pull_params->host);
        std::memset(words, 0, kMaxVertexBindings * 2 * sizeof(u32));
        static_assert(kMaxVertexBindings * 2 * sizeof(u32) >= g::VertexPullSlot::kReadableBytes);
        const usize pulls = gs->pull_bindings.size();
        std::vector<u64> addresses(pulls);
        std::vector<const g::BackendBuffer*> resident(pulls);
        if (!pull_vertices(state, gs->pull_bindings, addresses.data(), words, pull_params->address, resident.data())) {
            return false;
        }
        resident.insert(resident.end(), {assembly->buffer, records_in->buffer, params_a->buffer, pull_params->buffer,
                                         index_heap});
        addresses.push_back(pull_params->address);
        addresses.push_back(records_in->address);
        addresses.push_back(params_a->address);
        addresses.push_back(assembly->address);
        addresses.push_back(index_heap ? index_aligned : params_a->address);
        if (!bind_table(dispatch, addresses, resident) || !m_backend->dispatch(dispatch)) return refuse_draw(__LINE__);
    }
    // Pass B.
    {
        g::BackendDispatchCall dispatch{};
        dispatch.pipeline = gs->geometry_kernel.get();
        prepare(dispatch, gs->geometry_push);
        dispatch.group_count_x = static_cast<u32>((cap_threads + g::kGsKernelLocalSize - 1) / g::kGsKernelLocalSize);
        const std::vector<u64> addresses{records_in->address, params_b->address, assembly->address,
                                         records_out->address, indices->address, record_address};
        const std::vector<const g::BackendBuffer*> resident{records_in->buffer, params_b->buffer, assembly->buffer,
                                                            records_out->buffer, indices->buffer, record};
        if (!bind_table(dispatch, addresses, resident) || !m_backend->dispatch(dispatch)) return refuse_draw(__LINE__);
    }
    if (!rasterize) return true;

    // Pass C: every index region, as a list. The kernels write by address,
    // which no hazard tracking sees.
    m_backend->stage_barrier(Device::kStageCompute, Device::kStageVertex);
    const auto table = span(2 * sizeof(u64));
    if (!table) return refuse_draw(__LINE__);
    auto* slots = reinterpret_cast<u64*>(table->host);
    slots[0] = records_out->address;
    slots[1] = records_out->address;
    call.vertex_pull_table = table->buffer;
    call.vertex_pull_table_offset = table->offset;
    call.vertex_buffers[0] = records_out->buffer;
    call.topology = pipeline.topology;
    call.index_buffer = indices->buffer;
    call.index_32bit = true;
    call.index_buffer_offset = indices->offset;
    call.index_count = static_cast<u32>(cap_threads * per_invocation);
    call.instance_count = 1;
    call.first_instance = 0;
    call.base_vertex = 0;
    if (!call.index_count) return true;
    return submit_draw(state, entry, pass_desc, call);
}

bool VulkanManager::bind_depth_bounds(CommandBufferState_& state, const GraphicsPipelineState& pipeline,
                                      const ::vitreo::graphics::BackendRenderPassDesc& pass,
                                      ::vitreo::graphics::BackendDrawCall& call) {
    namespace g = ::vitreo::graphics;
    if (pipeline.depth_bounds_set == ~0u) return true;
    // The subpass's depth view and its image.
    const auto render_pass = m_render_passes.find(state.pass.pass);
    if (render_pass == m_render_passes.end() || !pass.depth_stencil_target) return false;
    const auto& sub = render_pass->second.subpasses[state.pass.subpass];
    if (sub.depth.attachment == l::attachment_unused) return false;
    const auto view = m_image_views.find(state.pass.views[sub.depth.attachment]);
    if (view == m_image_views.end()) return false;
    const auto image = m_images.find(view->second.image);
    if (image == m_images.end() || !image->second.texture) return false;
    const auto& img = image->second;
    const u32 level = pass.depth_level, first = pass.depth_slice, layers = std::max(pass.depth_array_size, 1u);
    const u32 width = std::max(1u, img.width >> level), height = std::max(1u, img.height >> level);
    const u32 samples = std::max(img.samples, 1u);
    // A draw that writes no depth reads the attachment itself: the backend
    // begins a new encoder only when an earlier draw in the open one wrote
    // depth, so a run of such draws (deferred lights) copies nothing. One
    // that writes depth reads a copy, reused across draws: each copies before
    // it reads, in command order.
    g::BackendTexture2D* source = img.texture.get();
    u32 source_level = level, source_layer = first;
    if (call.depth_write_enabled) {
        auto& copy = m_depth_bounds_copies[{state.device, static_cast<u32>(img.pixel_format), width, height, layers,
                                            samples}];
        if (!copy) {
            g::BackendTexture2DDesc desc{};
            desc.width = width;
            desc.height = height;
            desc.array_size = layers;
            desc.pixel_format = img.pixel_format;
            desc.shader_resource = true;
            desc.depth_stencil = true;
            desc.sample_count = samples;
            copy = m_backend->create_texture_2d(desc, nullptr, 0);
            if (!copy || !copy->valid()) {
                copy.reset();
                return false;
            }
        }
        const AttachmentCopies ordered(*m_backend);
        for (u32 layer = 0; layer < layers; ++layer) {
            if (!m_backend->copy_texture_2d_region(copy.get(), 0, 0, img.texture.get(), 0, 0, width, height, 0, layer,
                                                   level, first + layer)) return false;
        }
        source = copy.get();
        source_level = source_layer = 0;
    }
    // The bounds: the pipeline's, or VK_DYNAMIC_STATE_DEPTH_BOUNDS's.
    const bool dynamic = (pipeline.dynamic_states & (1u << l::dynamic_depth_bounds)) != 0;
    const float bounds[2] = {dynamic ? state.dynamic.min_depth_bounds : pipeline.min_depth_bounds,
                             dynamic ? state.dynamic.max_depth_bounds : pipeline.max_depth_bounds};
    const auto span = upload(state, 16);
    if (!span) return false;
    std::memcpy(span->host, bounds, sizeof(bounds));
    std::shared_ptr<g::BackendDescriptorTable> table =
        m_backend->create_descriptor_table({3, g::BackendDescriptorClass::Buffer});
    g::BackendTextureViewDesc texture_view{};
    texture_view.dimension = samples > 1 ? g::BackendTextureViewDimension::Texture2DMSArray
                                         : g::BackendTextureViewDimension::Texture2DArray;
    texture_view.most_detailed_mip = source_level;
    texture_view.mip_levels = 1;
    texture_view.first_array_slice = source_layer;
    texture_view.array_size = layers;
    if (!table || !table->valid() || !table->set_texture(0, source, texture_view) ||
        !table->set_buffer(1, span->buffer, span->offset) || !table->set_buffer(2, span->buffer, span->offset)) {
        return false;
    }
    call.fragment_descriptor_tables[pipeline.depth_bounds_set] = table.get();
    state.transient_tables.push_back(std::move(table));
    return true;
}

const ::vitreo::graphics::BackendRenderPassDesc* VulkanManager::draw_pass(CommandBufferState_& state, u32 samples) {
    DrawState& drawing = *state.drawing;
    if (!drawing.pass_described) {
        drawing.pass.reset();
        if (!subpass_render_pass(state, drawing.pass_desc)) return nullptr;
        drawing.pass_described = true;
    }
    auto& desc = drawing.pass_desc;
    auto* const counter = state.occlusion.counter.get();
    if (desc.attachmentless_samples != samples || desc.occlusion_counter != counter) {
        desc.attachmentless_samples = samples;
        desc.occlusion_counter = counter;
        drawing.pass.reset();
    }
    return &desc;
}

bool VulkanManager::submit_draw(CommandBufferState_& state, PipelineState& entry,
                                const ::vitreo::graphics::BackendRenderPassDesc& pass_desc, ::vitreo::graphics::BackendDrawCall& call) {
    const auto& pipeline = *entry.graphics;
    // Fragment-shader invocations of a statistics query: the pipeline's
    // counting variant adds them to the query's record.
    if (state.statistics.tally && (state.statistics.mask & l::statistic_fs_invocations) &&
        pipeline.statistics_source) {
        if (const auto* counting = statistics_fragment_pipeline(*entry.graphics)) {
            call.pipeline = counting;
            call.fragment_statistics_buffer = state.statistics.tally->fragment_record->buffer();
        }
    }
    if (!pipeline.view_mask) {
        if (!bind_depth_bounds(state, pipeline, pass_desc, call)) return refuse_draw(__LINE__);
        // The last draw's pass again when nothing was recorded since.
        auto& render_pass = state.drawing->pass;
        if (!render_pass || !render_pass->resume()) {
            if (state.pass.undefined.any()) {
                // The subpass's first pass: a later one loads what it drew.
                const auto undefined = std::exchange(state.pass.undefined, {});
                auto first = pass_desc;
                first.color_contents_undefined = undefined.colors;
                first.depth_contents_undefined = undefined.depth;
                first.stencil_contents_undefined = undefined.stencil;
                render_pass = m_backend->create_render_pass_standalone(first);
            } else {
                render_pass = m_backend->create_render_pass_standalone(pass_desc);
            }
        }
        if (!render_pass || !render_pass->valid()) return refuse_draw(__LINE__);
        const bool drawn = render_pass->draw(call);
        return render_pass->end() && drawn;
    }
    // Multiview: once per view, into that layer of every attachment, with
    // the view index after the guest's push constants.
    std::array<u8, max_push_constants + 4> constants{};
    std::memcpy(constants.data(), state.push_constants.data(), max_push_constants);
    call.vertex_constants = call.fragment_constants = constants.data();
    call.vertex_constants_size = call.fragment_constants_size = constants.size();
    for (u32 view = 0; view < 32; ++view) {
        if (!(pipeline.view_mask & (1u << view))) continue;
        // VIEW_INDEX_FROM_DEVICE_INDEX: ViewIndex is DeviceIndex (0) in every view.
        const u32 view_index = pipeline.view_index_from_device ? 0u : view;
        std::memcpy(constants.data() + max_push_constants, &view_index, sizeof(view_index));
        ::vitreo::graphics::BackendRenderPassDesc layered = pass_desc;
        for (u32 i = 0; i < ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS; ++i) {
            if (layered.color_targets[i]) layered.color_slices[i] += view;
            if (layered.color_targets_3d[i]) layered.color_depth_planes[i] += view;
            layered.color_array_sizes[i] = 1;
        }
        if (layered.depth_stencil_target) {
            layered.depth_slice += view;
            layered.depth_array_size = 1;
        }
        if (!bind_depth_bounds(state, pipeline, layered, call)) return refuse_draw(__LINE__);
        auto render_pass = m_backend->create_render_pass_standalone(layered);
        if (!render_pass || !render_pass->valid()) return refuse_draw(__LINE__);
        const bool drawn = render_pass->draw(call);
        if (!render_pass->end() || !drawn) return refuse_draw(__LINE__);
    }
    return true;
}

bool VulkanManager::draw_changes_only_its_command_buffer(const CommandBufferState_& state) const {
    if (state.drawing && state.drawing->epoch == m_object_epoch && !(state.draw_changes & kPipelineChange) &&
        state.drawing->plain) return !state.statistics.tally;
    const auto found = m_pipelines.find(state.graphics_pipeline);
    if (found == m_pipelines.end() || !found->second.graphics) return true;  // refused below
    const auto& pipeline = *found->second.graphics;
    return (!pipeline.geometry || pipeline.tessellation) && !pipeline.adjacency_list && !pipeline.view_mask &&
           !state.statistics.tally &&
           pipeline.vk_topology != l::topology_triangle_fan &&
           // Its copy of the depth attachment is the device's (bind_depth_bounds).
           (pipeline.depth_bounds_set == ~0u || !(pipeline.depth_test && pipeline.depth_write));
}

void VulkanManager::record_draw(Marshaler& m, DrawKind kind) {
    std::shared_lock shared(m_queue_mutex.objects);
    std::unique_lock exclusive(m_queue_mutex, std::defer_lock);
    auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command != m_command_buffers.end() &&
        (kind == DrawKind::IndirectCount || kind == DrawKind::IndexedIndirectCount ||
         !draw_changes_only_its_command_buffer(command->second))) {
        shared.unlock();
        exclusive.lock();
        command = m_command_buffers.find(m.arg_ptr(0));
    }
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    DrawRequest request;
    request.kind = kind;
    switch (kind) {
    case DrawKind::Direct:
        // (cb, vertexCount, instanceCount, firstVertex, firstInstance)
        request.params.count = m.arg32(1);
        request.params.instances = m.arg32(2);
        request.params.first = m.arg32(3);
        request.params.first_instance = m.arg32(4);
        break;
    case DrawKind::Indexed:
        // (cb, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance)
        request.params.indexed = true;
        request.params.count = m.arg32(1);
        request.params.instances = m.arg32(2);
        request.params.first = m.arg32(3);
        request.params.vertex_offset = static_cast<i32>(m.arg32(4));
        request.params.first_instance = m.arg32(5);
        break;
    default: {
        // (cb, buffer, offset, drawCount, stride) or, for the count variants,
        // (cb, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride).
        usize index = 1;
        request.buffer = read_handle64(m, index);
        request.offset = read_handle64(m, index);
        if (kind == DrawKind::IndirectCount || kind == DrawKind::IndexedIndirectCount) {
            request.count_buffer = read_handle64(m, index);
            request.count_offset = read_handle64(m, index);
        }
        request.draw_count = m.arg32(index++);
        request.stride = m.arg32(index);
        break;
    }
    }
    if (state.continue_pass) {
        // A render-pass-continue secondary: the draw runs when a primary
        // executes this buffer, with the bindings it has now.
        DrawSnapshot snapshot{state.graphics_pipeline, state.vertex_bindings, state.vertex_bindings_set,
                              state.index_buffer, state.index_offset, state.index_type, state.dynamic,
                              state.push_constants, state.graphics_descriptor_sets};
        state.deferred.push_back([this, snapshot, request](CommandBufferState_& target) {
            target.graphics_pipeline = snapshot.graphics_pipeline;
            target.vertex_bindings = snapshot.vertex_bindings;
            target.vertex_bindings_set = snapshot.vertex_bindings_set;
            target.index_buffer = snapshot.index_buffer;
            target.index_offset = snapshot.index_offset;
            target.index_type = snapshot.index_type;
            target.dynamic = snapshot.dynamic;
            target.push_constants = snapshot.push_constants;
            target.graphics_descriptor_sets = snapshot.graphics_descriptor_sets;
            target.draw_changes |= kEveryDrawChange & ~kSubpassChange;
            return execute_draw(target, request, true);
        });
        return;
    }
    state.recording_failed = true;
    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (!capture.active()) {
        (void)refuse_draw(__LINE__);
        return;
    }
    if (execute_draw(state, request, false)) state.recording_failed = false;
}

bool VulkanManager::execute_draw(CommandBufferState_& state, const DrawRequest& request, bool from_secondary) {
    DrawParams params = request.params;
    params.from_secondary = from_secondary;
    switch (request.kind) {
    case DrawKind::Direct:
        return draw_once(state, params);
    case DrawKind::Indexed: {
        // VUID-vkCmdDrawIndexed-robustBufferAccess2-07825: the indices lie in
        // the bound index buffer.
        const u64 size = state.index_type == l::index_type_uint32 ? 4 : 2;
        u64 bytes = 0;
        if (const auto* const place = locate({state.index_buffer, state.index_offset}, state.index_place)) {
            bytes = place->bytes;
        } else {
            const auto buffer = m_buffers.find(state.index_buffer);
            if (buffer == m_buffers.end()) return false;
            bytes = buffer->second.size - state.index_offset;
        }
        if ((u64{params.first} + params.count) * size > bytes) return false;
        return draw_once(state, params);
    }
    default:
        break;
    }
    const DrawKind kind = request.kind;
    const bool indexed = kind == DrawKind::IndexedIndirect || kind == DrawKind::IndexedIndirectCount;
    const bool counted = kind == DrawKind::IndirectCount || kind == DrawKind::IndexedIndirectCount;
    const u64 offset = request.offset, count_offset = request.count_offset;
    const u32 draw_count = request.draw_count, stride = request.stride;
    const u32 command_bytes = indexed ? l::DrawIndexedIndirectCommand_size(false) : l::DrawIndirectCommand_size(false);
    const auto buffer_heap = [&](u64 h, u64& base, u64& size) -> const ::vitreo::graphics::BackendBuffer* {
        const auto buffer = m_buffers.find(h);
        if (buffer == m_buffers.end() || buffer->second.device != state.device || !buffer->second.bound ||
            !(buffer->second.usage & l::buffer_indirect)) return nullptr;
        const auto memory = m_allocations.find(buffer->second.bound_memory);
        if (memory == m_allocations.end() || !memory->second.heap) return nullptr;
        base = buffer->second.bound_offset;
        size = buffer->second.size;
        state.recording->use_buffer(h);
        return memory->second.heap->buffer();
    };
    u64 base = 0, size = 0;
    const auto* heap = buffer_heap(request.buffer, base, size);
    // VUID-vkCmdDrawIndirect-offset-02710, -drawCount-00476/-00487/-00488,
    // -drawCount-02718 (multiDrawIndirect).
    if (!heap || offset % 4 || offset >= size) return false;
    if (!counted && draw_count > 1 && !m_devices.at(state.device).multi_draw_indirect) return false;
    if (draw_count > 1 && (stride % 4 || stride < command_bytes)) return false;
    if (!counted && draw_count && offset + u64{draw_count - 1} * stride + command_bytes > size) return false;
    params.indexed = indexed;
    if (indexed && !state.index_buffer) return false;
    if (!counted) {
        for (u32 i = 0; i < draw_count; ++i) {
            params.indirect = heap;
            params.indirect_offset = base + offset + u64{i} * stride;
            params.draw_index = i;
            if (!draw_once(state, params)) return false;
        }
        return true;
    }
    u64 count_base = 0, count_size = 0;
    const auto* count_heap = buffer_heap(request.count_buffer, count_base, count_size);
    // VUID-vkCmdDrawIndirectCount-countBufferOffset-02716/-04129, -stride-03110.
    if (!count_heap || count_offset % 4 || count_offset + 4 > count_size || stride % 4 || stride < command_bytes ||
        !m_devices.at(state.device).draw_indirect_count) return false;
    if (!draw_count) return true;
    auto* kernel = helper_kernel(HelperKind::Count);
    if (!kernel) return false;
    const auto copy = upload(state, usize{draw_count} * command_bytes);
    const u64 src_byte = base + offset, count_byte = count_base + count_offset;
    if (!copy || src_byte / 4 > 0xFFFFFFFFull || count_byte / 4 > 0xFFFFFFFFull) return false;
    struct {
        u32 src_word, stride_words, count_word, max_draws, command_words;
    } push{static_cast<u32>(src_byte / 4), stride / 4, static_cast<u32>(count_byte / 4), draw_count, command_bytes / 4};
    ::vitreo::graphics::BackendDispatchCall dispatch{};
    dispatch.pipeline = kernel->pipeline.get();
    dispatch.threads_per_group_x = kernel->local_size;
    dispatch.group_count_x = (draw_count + kernel->local_size - 1) / kernel->local_size;
    dispatch.group_count_y = dispatch.group_count_z = 1;
    dispatch.buffers[kernel->buffer_index[0]] = heap;
    dispatch.buffers[kernel->buffer_index[1]] = count_heap;
    dispatch.buffers[kernel->buffer_index[2]] = copy->buffer;
    dispatch.buffer_offsets[kernel->buffer_index[2]] = copy->offset;
    dispatch.constants = &push;
    dispatch.constants_size = sizeof(push);
    // The kernels of a tessellated draw, hoisted, read the commands first.
    const auto bound = m_pipelines.find(state.graphics_pipeline);
    const bool ahead = bound != m_pipelines.end() && bound->second.graphics && bound->second.graphics->tessellation;
    if (!(ahead ? hoist(state, HoistStep::Count, dispatch) : m_backend->dispatch(dispatch))) return false;
    for (u32 i = 0; i < draw_count; ++i) {
        params.indirect = copy->buffer;
        params.indirect_offset = copy->offset + u64{i} * command_bytes;
        params.draw_index = i;
        if (!draw_once(state, params)) return false;
    }
    return true;
}

void VulkanManager::impl_vkCmdExecuteCommands(Marshaler& m) {
    // void vkCmdExecuteCommands(VkCommandBuffer, uint32_t, const VkCommandBuffer*)
    std::lock_guard lock(m_queue_mutex);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    state.recording_failed = true;
    const u32 count = m.arg32(1);
    const GuestAddr list = m.arg_ptr(2);
    // VUID-vkCmdExecuteCommands-bufferlevel: from a primary.
    if (state.secondary || !count || !list) return;
    std::optional<::vitreo::graphics::BackendCommandListCapture> capture(std::in_place, state.list.get());
    if (!capture->active()) return;
    const usize pointer = m.cpu_is_64bit() ? 8 : 4;
    for (u32 i = 0; i < count; ++i) {
        const auto handle = m.read_ptr(list + u64{i} * pointer);
        if (!handle) return;
        const auto found = m_command_buffers.find(handle.value());
        // VUID-vkCmdExecuteCommands-pCommandBuffers-00088 (secondary),
        // -00089 (executable or pending), -00091/-00092 (simultaneous use).
        if (found == m_command_buffers.end() || found == command || !found->second.secondary ||
            found->second.device != state.device ||
            (found->second.state != CommandBufferState::Executable &&
             !(found->second.state == CommandBufferState::Pending && (found->second.usage & l::command_simultaneous)))) {
            return;
        }
        auto& secondary = found->second;
        // Its operations and buffers go where its commands go, segment by
        // segment.
        usize ops_taken = 0, buffers_taken = 0;
        const auto take = [&](usize ops_end, usize buffers_end) {
            const auto ops = std::span(secondary.completion_ops).subspan(ops_taken, ops_end - ops_taken);
            state.completion_ops.insert(state.completion_ops.end(), ops.begin(), ops.end());
            const auto used = std::span(secondary.recording->buffers).subspan(buffers_taken, buffers_end - buffers_taken);
            state.recording->buffers.insert(state.recording->buffers.end(), used.begin(), used.end());
            ops_taken = ops_end;
            buffers_taken = buffers_end;
        };
        if (state.active_pass) {
            // VUID-vkCmdExecuteCommands-pCommandBuffers-00094/-00096/-00098/
            // -00099/-contents-06018: a render-pass-continue secondary of a
            // compatible pass and this subpass, in a subpass begun for them.
            const auto pass = m_render_passes.find(state.pass.pass);
            const auto inherited = m_render_passes.find(secondary.inherited_pass);
            if (!secondary.continue_pass || !state.pass.secondary_contents || pass == m_render_passes.end() ||
                inherited == m_render_passes.end() || !pass->second.compatible(inherited->second) ||
                secondary.inherited_subpass != state.pass.subpass ||
                (secondary.inherited_framebuffer && secondary.inherited_framebuffer != state.pass.framebuffer)) {
                return;
            }
            for (const auto& operation : secondary.deferred) {
                if (!operation(state)) return;
            }
        } else {
            // VUID-vkCmdExecuteCommands-pCommandBuffers-00100.
            if (secondary.continue_pass || !secondary.list) return;
            for (const auto& segment : secondary.segments) {
                if (!m_backend->submit_command_list(segment.list.get())) return;
                take(segment.ops_end, segment.buffers_end);
                capture.reset();
                if (!close_segment(state, segment.copy)) return;
                capture.emplace(state.list.get());
                if (!capture->active()) return;
            }
            if (!m_backend->submit_command_list(secondary.list.get())) return;
            // Its dispatches were recorded outside any query of this buffer
            // (executing secondaries inside a query needs inheritedQueries,
            // which is not offered); a render-pass-continue secondary's draws
            // run here and are counted.
            if (state.statistics.tally && secondary.has_dispatches &&
                (state.statistics.mask & l::statistic_cs_invocations)) {
                warn_once("vkCmdExecuteCommands: COMPUTE_SHADER_INVOCATIONS of a secondary command buffer's "
                          "dispatches inside a pipeline-statistics query (inheritedQueries); they are left out");
            }
            // Its scratch stays alive with this buffer (ahead of this
            // buffer's own blocks, which upload() keeps filling from the back:
            // when there are none, the secondary's last block counts as full).
            const bool own = !state.upload_blocks.empty();
            state.upload_blocks.insert(state.upload_blocks.begin(), secondary.upload_blocks.begin(),
                                       secondary.upload_blocks.end());
            if (!own && !state.upload_blocks.empty()) state.upload_used = state.upload_blocks.back()->size();
        }
        // The primary uses every set the secondary recorded.
        for (const auto& use : secondary.recording->sets) state.recording->sets.add(use.set, use.handle, use.generation);
        state.recording->images.insert(state.recording->images.end(), secondary.recording->images.begin(), secondary.recording->images.end());
        take(secondary.completion_ops.size(), secondary.recording->buffers.size());
        state.ops_use_gpu |= secondary.ops_use_gpu;
        state.recording->named_buffers.insert(state.recording->named_buffers.end(),
                                              secondary.recording->named_buffers.begin(),
                                              secondary.recording->named_buffers.end());
        for (const u64 pipeline : secondary.recording->pipelines) state.recording->use_pipeline(pipeline);
    }
    // Spec "Secondary Command Buffer Execution": the primary's bound state is
    // undefined afterwards.
    state.recording_failed = false;
}

void VulkanManager::impl_vkCmdDraw(Marshaler& m) { record_draw(m, DrawKind::Direct); }
void VulkanManager::impl_vkCmdDrawIndexed(Marshaler& m) { record_draw(m, DrawKind::Indexed); }
void VulkanManager::impl_vkCmdDrawIndirect(Marshaler& m) { record_draw(m, DrawKind::Indirect); }
void VulkanManager::impl_vkCmdDrawIndexedIndirect(Marshaler& m) { record_draw(m, DrawKind::IndexedIndirect); }
void VulkanManager::impl_vkCmdDrawIndirectCount(Marshaler& m) { record_draw(m, DrawKind::IndirectCount); }
void VulkanManager::impl_vkCmdDrawIndexedIndirectCount(Marshaler& m) {
    record_draw(m, DrawKind::IndexedIndirectCount);
}

} // namespace vitreo::winapi::vulkan
