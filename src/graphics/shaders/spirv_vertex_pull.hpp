// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <vector>

/// @file spirv_vertex_pull.hpp
/// @brief Replaces a SPIR-V vertex shader's vertex inputs with buffer fetches.
///
/// Vulkan vertex input (spec "Fixed-Function Vertex Processing"): attribute
/// `location` reads `format` from binding `binding` at
/// `offset + index * stride`, index being the vertex index (VertexIndex, which
/// includes the vertex offset) or the instance index (InstanceIndex, which
/// includes firstInstance) by the binding's input rate. Components the format
/// lacks read as 0 except the fourth, which reads 1 (1.0 for float, 1 for
/// integer types).
///
/// An input matrix takes one Location per column, an input array one per
/// element (each at the array's Component), and a scalar or vector input
/// reads the attribute's components from its Component decoration on (spec
/// "Vertex Input Description").
///
/// The pass makes each such Input variable Private, declares one storage
/// buffer of words per binding at (`descriptor_set`, binding), and at entry
/// decodes every attribute from it. A binding's buffer is bound at its offset
/// rounded down to 4 bytes (vertex buffer offsets need only component
/// alignment, spec "Vertex Input Address Calculation"); one more storage
/// buffer of words at (`descriptor_set`, `params_binding`) holds, per binding
/// b, word 2b = the byte bias of the binding's start past that base and word
/// 2b+1 = the indices its range holds (vertex_pull_slot). With `robust` an
/// index past those reads (0, 0, 0, 1) from every attribute of the binding.
/// Spec "Robust Buffer Access": when one read lies outside the bound range,
/// the invocation's other reads through that binding may count as outside
/// too, and (0, 0, 0, 1) is one of the values such a read may give.
/// `invariant_position` decorates the Position output Invariant (Metal
/// preserveInvariance keeps depth prepasses exact).
///
/// The fetch is the cheapest the layout allows, since a scene's vertices all
/// pay it: an attribute whose stride and offset are multiples of 4 is read by
/// word index, normalized and half components convert four or two at a time,
/// and the out-of-range value is chosen without a branch.

namespace vitreo::graphics {

/// How one attribute's components are stored.
enum class VertexComponentKind : u8 { Unorm, Snorm, Uscaled, Sscaled, Uint, Sint, Float };

/// A vertex format's memory layout.
enum class VertexPacking : u8 {
    Components,     ///< `components` fields of `component_bits` each.
    Packed2101010,  ///< One 32-bit word: 10/10/10/2 from bit 0.
    Packed11_11_10, ///< One 32-bit word: unsigned 11/11/10-bit floats.
};

struct VertexAttributeFormat {
    VertexPacking packing{VertexPacking::Components};
    VertexComponentKind kind{VertexComponentKind::Float};
    u8 components{4};
    u8 component_bits{32};
    /// Memory holds B, G, R (A): the first and third components exchange.
    bool swap_rb{false};
    [[nodiscard]] u32 bytes() const noexcept {
        return packing == VertexPacking::Components ? components * component_bits / 8u : 4u;
    }
};

struct VertexPullAttribute {
    u32 location{0};
    u32 binding{0};
    u32 offset{0};
    VertexAttributeFormat format;
};

struct VertexPullBinding {
    u32 binding{0};
    u32 stride{0};
    bool per_instance{false};
};

struct VertexPullLayout {
    std::vector<VertexPullAttribute> attributes;
    std::vector<VertexPullBinding> bindings;
    u32 descriptor_set{4};
    /// Binding of the per-binding bias/range words (past every vertex
    /// binding number: maxVertexInputBindings is 32).
    u32 params_binding{32};
    bool robust{true};
    bool invariant_position{true};
};

/// A binding the rewritten shader reads.
struct VertexPullBindingUse {
    u32 binding{0};
    u32 stride{0};
    /// One past the last byte of index 0's attributes the shader reads; 0
    /// without `robust`, where every index is the application's promise.
    u32 extent{0};

    /// How many indices from 0 on have those attributes within `bytes` bytes
    /// of the binding's start.
    [[nodiscard]] u32 indices(u64 bytes) const noexcept {
        if (bytes < extent) return 0;
        if (!stride) return ~0u;
        const u64 count = (bytes - extent) / stride + 1;
        return count < ~0u ? static_cast<u32>(count) : ~0u;
    }
};

/// What a draw puts into the pull table and the params buffer for a binding.
struct VertexPullSlot {
    /// An index past the range reads the first bytes at `address` all the
    /// same, and the shader drops them: no attribute has more than these.
    static constexpr u32 kReadableBytes = 16;

    u64 address{0};
    u32 bias{0};
    u32 indices{0};
};

/// The slot of a binding whose range is `bytes` bytes from `address` on. A
/// range that holds an index has the first bytes of every attribute the
/// shader reads; for one that holds none the slot names `readable`, the
/// address of VertexPullSlot::kReadableBytes bytes the draw may read.
[[nodiscard]] inline VertexPullSlot vertex_pull_slot(const VertexPullBindingUse& use, u64 address, u64 bytes,
                                                     u64 readable) noexcept {
    // The shader counts bytes in 32 bits, the bias included.
    constexpr u64 kCountable = 0xFFFFFFFCull;
    const u32 indices = use.indices(std::min(bytes, kCountable));
    return {indices ? address & ~u64{3} : readable, static_cast<u32>(address & 3), indices};
}

/// The params buffer's words for `bindings` (up to the highest one).
[[nodiscard]] inline usize vertex_pull_param_words(std::span<const VertexPullBindingUse> bindings) noexcept {
    usize words = 0;
    for (const auto& use : bindings) words = std::max<usize>(words, (usize{use.binding} + 1) * 2);
    return words;
}

struct VertexPullResult {
    std::vector<u32> words;
    /// Bindings the rewritten shader reads (each a storage buffer at
    /// (descriptor_set, binding)); the params buffer is read whenever this is
    /// not empty.
    std::vector<VertexPullBindingUse> used_bindings;
    std::string failure;
    [[nodiscard]] bool valid() const noexcept { return !words.empty(); }
};

/// Rewrites the vertex entry point `entry_point` of `words`. Fails (with
/// `failure`) when an input location has no attribute, an attribute's
/// component type does not match its format, or the module cannot be followed.
[[nodiscard]] VertexPullResult apply_vertex_pull(std::span<const u32> words, std::string_view entry_point,
                                                 const VertexPullLayout& layout);

/// The highest descriptor set below `set_count` that `words` decorates no
/// variable with (the set the pull buffers can take without meeting a
/// resource of the shader's own); nullopt when every one is used or the
/// module cannot be followed.
[[nodiscard]] std::optional<u32> vertex_pull_free_set(std::span<const u32> words, u32 set_count);

} // namespace vitreo::graphics
