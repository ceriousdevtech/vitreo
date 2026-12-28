// SPDX-License-Identifier: LGPL-2.1-only

/// @file dxbc_to_spirv_typed_raw.cpp
/// @brief Typed buffer views read and written as raw memory.
///
/// Learn (D3D12_BUFFER_SRV / D3D12_BUFFER_UAV): a typed buffer view is
/// NumElements elements of its DXGI format from FirstElement, and ld,
/// ld_uav_typed and store_uav_typed convert each element with the format's
/// rules (D3D11.3 3.2 "Data Conversion"). The normal path lets the backend's
/// texture-buffer hardware do that conversion. A view the backend cannot
/// alias as a texture (Metal returns no texture for a placement sparse
/// buffer, at any offset) is marked kTypedBufferRaw in its side-buffer entry
/// and carries a device address and a description of its format instead
/// (dxbc_to_spirv.hpp). This file reads that memory through a
/// PhysicalStorageBuffer pointer and converts the channels itself.
///
/// Conversions (D3D11.3 3.2.3): UNORM n bits to float divides by 2^n - 1;
/// SNORM sign-extends, divides by 2^(n-1) - 1, and the most negative code
/// clamps to -1. Float to UNORM / SNORM clamps to [0, 1] / [-1, 1], NaN is 0,
/// and the product is rounded to the nearest code. UINT / SINT to fewer bits
/// clamp to the target range (3.2.3.13). FLOAT11 / FLOAT10 have no sign:
/// negative values store 0 (3.1.6), and float conversion rounds toward zero.
/// FLOAT16 uses the backend's half conversion, as the texture path does.

#include "graphics/shaders/dxbc_to_spirv_internal.hpp"

#include <functional>
#include <span>

namespace vitreo::graphics::dxbc_spirv_detail {

namespace {
constexpr u32 kChannelMask = 0xFFFFu;
/// Word 7's Shader4ComponentMapping bits, and D3D12_DEFAULT_SHADER_4_
/// COMPONENT_MAPPING in them (R, G, B, A in order).
constexpr u32 kTypedRawMappingMask = 0x1FFFu;
constexpr u32 kTypedRawDefaultMapping = 0x1688u;
}  // namespace

u32 DxbcTranslator::typed_raw_word(bool uav, u32 slot, u32 word) {
    const u32 variable = uav ? m_uav_typed_bias_var : m_srv_typed_bias_var;
    if (variable == 0) return 0;
    const u32 index = descriptor_slot_index(uav, slot);
    if (index == 0) return 0;
    // Runtime-owned and immutable for the draw, like the view limits
    // (m_view_size_values): a later read takes a dominating one's value.
    const bool window = heap_window_key(uav, slot);
    auto& cached = m_typed_raw_words[{window ? 0u : variable, index, word}];
    for (auto it = cached.rbegin(); it != cached.rend(); ++it) {
        if (m_builder.dominates_here(it->mark)) return it->value;
    }
    const auto keep = [&](u32 value) {
        m_builder.emit_name(value, "vitreo_view_limit_snapshot");
        cached.push_back({value, m_builder.dominance_mark()});
        return value;
    };
    // A heap window element's record is in the heap's side buffer, at the
    // same word offsets (kDescriptorHeapWindowSideWords).
    if (window) return keep(heap_window_side_word(index, word));
    u32 at = m_builder.emit_imul(
        m_type_uint, index,
        m_builder.emit_constant_int(m_type_uint, kTypedBufferEntryWords));
    if (word != 0) {
        at = m_builder.emit_iadd(m_type_uint, at,
                                 m_builder.emit_constant_int(m_type_uint, word));
    }
    return keep(m_builder.emit_load(
        m_type_uint,
        m_builder.emit_access_chain(m_type_ptr_storage_buffer_uint, variable,
                                    {m_const_u0, at})));
}

void DxbcTranslator::load_typed_raw_words(bool uav, u32 slot) {
    for (u32 word = 0; word < kTypedBufferEntryWords; ++word) {
        (void)typed_raw_word(uav, slot, word);
    }
}

DxbcTranslator::TypedRawSplit DxbcTranslator::typed_raw_begin(bool uav, u32 slot,
                                                              bool reads) {
    const u32 entry = typed_raw_word(uav, slot, 0);
    if (entry == 0) return {};
    if (reads) load_typed_raw_words(uav, slot);
    const u32 raw = m_builder.emit_inotequal(
        m_type_bool,
        m_builder.emit_bitwise_and(
            m_type_uint, entry,
            m_builder.emit_constant_int(m_type_uint, kTypedBufferRaw)),
        m_const_u0);
    return begin_typed_view_split(raw);
}

DxbcTranslator::TypedRawSplit DxbcTranslator::begin_typed_view_split(u32 condition) {
    TypedRawSplit split;
    if (condition == 0) return split;
    split.active = true;
    const u32 raw_block = m_builder.allocate_id();
    split.texture_block = m_builder.allocate_id();
    split.merge = m_builder.allocate_id();
    m_builder.emit_selection_merge(split.merge);
    m_builder.emit_branch_conditional(condition, raw_block, split.texture_block);
    m_builder.emit_label_id(raw_block);
    return split;
}

DxbcTranslator::TypedRawSplit DxbcTranslator::typed_texture_begin(u32 slot,
                                                                  u32 return_type) {
    if (!heap_window_key(false, slot)) return {};
    const u32 entry = typed_raw_word(false, slot, 0);
    if (entry == 0) return {};
    // In front of every branch, as typed_raw_begin has them.
    load_typed_raw_words(false, slot);
    const u32 texture = return_type == 4u   ? kTypedBufferTextureUint
                        : return_type == 3u ? kTypedBufferTextureSint
                                            : kTypedBufferTextureFloat;
    return begin_typed_view_split(m_builder.emit_inotequal(
        m_type_bool,
        m_builder.emit_bitwise_and(m_type_uint, entry,
                                   m_builder.emit_constant_int(m_type_uint, texture)),
        m_const_u0));
}

u32 DxbcTranslator::typed_texture_load(u32 slot, u32 element, u32 return_type,
                                       u32 result_type, u32 image_type) {
    auto& b = m_builder;
    const ResourceRange* range = find_range(DxbcRegisterClass::ShaderResource, slot);
    const u32 entry = typed_raw_word(false, slot, 0);
    const u32 heap_slot = descriptor_slot_index(false, slot);
    const u32 index = heap_slot != 0 ? heap_window_aux_index(heap_slot) : 0u;
    if (range == nullptr || index == 0) return 0;
    const u32 in_view = b.emit_integer_compare(
        SpvOp::OpULessThan, m_type_bool, element, typed_raw_count(false, slot));
    const u32 read_block = b.allocate_id();
    const u32 outside_block = b.allocate_id();
    const u32 merge = b.allocate_id();
    b.emit_selection_merge(merge);
    b.emit_branch_conditional(in_view, read_block, outside_block);
    b.emit_label_id(read_block);
    const u32 pointer =
        b.emit_access_chain(range->element_pointer_type, range->variable, {index});
    if (m_nonuniform_slots.contains(heap_slot)) {
        b.emit_decorate(index, SpvDecoration::NonUniform);
        b.emit_decorate(pointer, SpvDecoration::NonUniform);
    }
    // The texture starts the entry's bias in front of FirstElement.
    const u32 read = b.emit_image_fetch_plain(
        result_type, b.emit_load(image_type, pointer),
        b.emit_iadd(m_type_uint, element, typed_buffer_bias(entry)));
    b.emit_branch(merge);
    b.emit_label_id(outside_block);
    const u32 outside = typed_buffer_out_of_view(result_type, return_type, entry);
    b.emit_branch(merge);
    b.emit_label_id(merge);
    return b.emit_phi(result_type, {{read, read_block}, {outside, outside_block}});
}

void DxbcTranslator::typed_raw_else(TypedRawSplit& split, u32 raw_value) {
    if (!split.active) return;
    split.raw_value = raw_value;
    split.raw_end = m_builder.allocate_id();
    m_builder.emit_branch(split.raw_end);
    m_builder.emit_label_id(split.raw_end);
    m_builder.emit_branch(split.merge);
    m_builder.emit_label_id(split.texture_block);
}

u32 DxbcTranslator::typed_raw_end(TypedRawSplit& split, u32 result_type,
                                  u32 texture_value) {
    if (!split.active) return texture_value;
    split.texture_end = m_builder.allocate_id();
    m_builder.emit_branch(split.texture_end);
    m_builder.emit_label_id(split.texture_end);
    m_builder.emit_branch(split.merge);
    m_builder.emit_label_id(split.merge);
    if (result_type == 0) return 0;
    return m_builder.emit_phi(result_type,
                              {{split.raw_value, split.raw_end},
                               {texture_value, split.texture_end}});
}

u32 DxbcTranslator::typed_raw_count(bool uav, u32 slot) {
    return typed_raw_word(uav, slot, 3);
}

u32 DxbcTranslator::typed_raw_pointer(bool uav, u32 slot, u32 byte_lo,
                                      u32 byte_hi) {
    return typed_raw_pointer_at(typed_raw_word(uav, slot, 1),
                                typed_raw_word(uav, slot, 2), byte_lo, byte_hi);
}

u32 DxbcTranslator::typed_raw_pointer_at(u32 lo, u32 hi, u32 byte_lo,
                                         u32 byte_hi, u32 vector_pointer_type) {
    if (m_type_ptr_physical_uint == 0) {
        m_builder.use_physical_storage_buffer();
        m_type_ptr_physical_uint = m_builder.emit_type_pointer(
            SpvStorageClass::PhysicalStorageBuffer, m_type_uint);
        // OpPtrAccessChain needs the stride of the pointee (SPIR-V 2.16.2).
        m_builder.emit_decorate(m_type_ptr_physical_uint,
                                SpvDecoration::ArrayStride, 4u);
    }
    // A type or decoration is written to its own section and the builder
    // stays there; the raw emit() below needs the function body again.
    m_builder.set_section(SpirvBuilder::Section::Functions);
    if (m_type_add_carry == 0) {
        m_type_add_carry = m_builder.emit_type_struct({m_type_uint, m_type_uint});
        m_builder.set_section(SpirvBuilder::Section::Functions);
    }
    const u32 sum = m_builder.allocate_id();
    m_builder.emit(SpvOp::OpIAddCarry, {m_type_add_carry, sum, lo, byte_lo});
    const u32 sum_lo = m_builder.emit_composite_extract(m_type_uint, sum, {0});
    const u32 carry = m_builder.emit_composite_extract(m_type_uint, sum, {1});
    const u32 sum_hi = m_builder.emit_iadd(
        m_type_uint, m_builder.emit_iadd(m_type_uint, hi, byte_hi), carry);
    const u32 address =
        m_builder.emit_composite_construct(m_type_uvec2, {sum_lo, sum_hi});
    if (vector_pointer_type != 0) {
        return m_builder.emit_bitcast(vector_pointer_type, address);
    }
    const u32 base = m_builder.emit_bitcast(m_type_ptr_physical_uint, address);
    // Element 0 of the pointer: the MSL backend makes that an lvalue
    // (`p[0]`), which its atomics take the address of; a bare bitcast
    // pointer is an rvalue there.
    const u32 element = m_builder.allocate_id();
    m_builder.emit(SpvOp::OpPtrAccessChain,
                   {m_type_ptr_physical_uint, element, base, m_const_u0});
    return element;
}

namespace {

/// Per-channel addressing shared by load and store: the 32-bit word that
/// holds the channel, the channel's shift in it, its width and kind, and
/// the all-ones value of its width.
struct RawChannel {
    u32 pointer{0};
    u32 shift{0};
    u32 width{0};
    u32 kind{0};
    u32 ones{0};
    u32 absent{0};
};

}  // namespace

u32 DxbcTranslator::typed_raw_load(bool uav, u32 slot, u32 element,
                                   u32 return_type, u32 result_type) {
    auto& b = m_builder;
    const auto cu = [&](u32 v) { return b.emit_constant_int(m_type_uint, v); };
    const u32 entry = typed_raw_word(uav, slot, 0);
    const u32 in_view = b.emit_integer_compare(
        SpvOp::OpULessThan, m_type_bool, element, typed_raw_count(uav, slot));
    const u32 read_block = b.allocate_id();
    const u32 read_end = b.allocate_id();
    const u32 outside_block = b.allocate_id();
    const u32 merge = b.allocate_id();
    b.emit_selection_merge(merge);
    b.emit_branch_conditional(in_view, read_block, outside_block);
    b.emit_label_id(read_block);

    const bool integer = return_type == 4u || return_type == 3u;
    // The conversion is one out-of-line function (emit_typed_raw_helpers).
    // The entry's words are its arguments, loaded in front of the branches
    // around the read (load_typed_raw_words): at an address constant for the
    // draw, the Metal compiler then loads them once, not at every call.
    // D3D11.3 19.1.3.3: a component the format lacks reads 0, alpha 1.
    if (m_typed_raw_load_fn == 0) m_typed_raw_load_fn = b.allocate_id();
    const u32 read = b.emit_bitcast(
        result_type,
        b.emit_function_call(
            m_type_uvec4, m_typed_raw_load_fn,
            {typed_raw_word(uav, slot, 1), typed_raw_word(uav, slot, 2),
             typed_raw_word(uav, slot, 4), typed_raw_word(uav, slot, 5),
             typed_raw_word(uav, slot, 6), typed_raw_word(uav, slot, 7), element,
             integer ? cu(1u) : cu(0x3F800000u)}));
    b.emit_branch(read_end);
    b.emit_label_id(read_end);
    b.emit_branch(merge);
    b.emit_label_id(outside_block);
    const u32 outside = typed_buffer_out_of_view(result_type, return_type, entry);
    b.emit_branch(merge);
    b.emit_label_id(merge);
    const u32 value =
        b.emit_phi(result_type, {{read, read_end}, {outside, outside_block}});
    if (uav) return value;
    // Learn (D3D12_SHADER_COMPONENT_MAPPING): an SRV's
    // Shader4ComponentMapping picks each returned component from the
    // view's R, G, B, A (0-3) or forces 0 (4) or 1 (5), three bits per
    // component from bit 0. Word 7 holds it (the default mapping when the
    // view has none), applied to every value the view returns, as the
    // texture path's swizzle is.
    // The default mapping keeps the value; another one is applied out of
    // line (emit_typed_raw_srv_mapping_helper).
    const u32 word7 = typed_raw_word(false, slot, 7);
    const u32 mapped_block = b.allocate_id();
    const u32 mapped_end = b.allocate_id();
    const u32 mapped_merge = b.allocate_id();
    const u32 unmapped = b.allocate_id();
    b.emit_branch(unmapped);
    b.emit_label_id(unmapped);
    const u32 remaps = b.emit_inotequal(
        m_type_bool, b.emit_bitwise_and(m_type_uint, word7, cu(kTypedRawMappingMask)),
        cu(kTypedRawDefaultMapping));
    b.emit_selection_merge(mapped_merge);
    b.emit_branch_conditional(remaps, mapped_block, mapped_merge);
    b.emit_label_id(mapped_block);
    const u32 mapped = b.emit_bitcast(
        result_type,
        b.emit_function_call(
            m_type_uvec4, typed_raw_srv_mapping_function(),
            {b.emit_bitcast(m_type_uvec4, value), word7,
             integer ? cu(1u) : cu(0x3F800000u)}));
    b.emit_branch(mapped_end);
    b.emit_label_id(mapped_end);
    b.emit_branch(mapped_merge);
    b.emit_label_id(mapped_merge);
    return b.emit_phi(result_type, {{value, unmapped}, {mapped, mapped_end}});
}

u32 DxbcTranslator::typed_raw_atomic(u32 slot, u32 element, SpvOp op,
                                     bool compares, u32 operand,
                                     u32 comparator, bool leader_gated,
                                     u32 scope, u32 semantics) {
    auto& b = m_builder;
    // Learn (Interlocked*): an atomic on a typed UAV acts on its 32-bit
    // R32_UINT / R32_SINT element. An element at or past NumElements runs
    // no atomic: nothing is written and the result is 0, as on the
    // texture path (dxbc_to_spirv_op_atomic.cpp).
    const u32 in_view = b.emit_integer_compare(
        SpvOp::OpULessThan, m_type_bool, element, typed_raw_count(true, slot));
    const u32 body = b.allocate_id();
    const u32 body_end = b.allocate_id();
    const u32 outside = b.allocate_id();
    const u32 merge = b.allocate_id();
    b.emit_selection_merge(merge);
    b.emit_branch_conditional(in_view, body, outside);
    b.emit_label_id(body);
    if (m_type_add_carry == 0) {
        m_type_add_carry = b.emit_type_struct({m_type_uint, m_type_uint});
        m_builder.set_section(SpirvBuilder::Section::Functions);
    }
    const u32 product = b.emit_umul_extended(m_type_add_carry, element,
                                             typed_raw_word(true, slot, 4));
    const u32 pointer = typed_raw_pointer(
        true, slot, b.emit_composite_extract(m_type_uint, product, {0}),
        b.emit_composite_extract(m_type_uint, product, {1}));
    u32 previous = 0;
    if (compares) {
        previous = b.emit_atomic_compare_exchange(m_type_uint, pointer, scope,
                                                  semantics, semantics,
                                                  operand, comparator);
    } else if (leader_gated && op == SpvOp::OpAtomicExchange) {
        const u32 exchange_block = b.allocate_id();
        const u32 read_block = b.allocate_id();
        const u32 exchanged_merge = b.allocate_id();
        b.emit_selection_merge(exchanged_merge);
        b.emit_branch_conditional(load_uav_leader(), exchange_block, read_block);
        b.emit_label_id(exchange_block);
        const u32 exchanged =
            b.emit_atomic_rmw(op, m_type_uint, pointer, scope, semantics, operand);
        b.emit_branch(exchanged_merge);
        b.emit_label_id(read_block);
        const u32 read = b.emit_atomic_compare_exchange(
            m_type_uint, pointer, scope, semantics, semantics, m_const_u0,
            m_const_u0);
        b.emit_branch(exchanged_merge);
        b.emit_label_id(exchanged_merge);
        previous = b.emit_phi(m_type_uint, {{exchanged, exchange_block},
                                            {read, read_block}});
    } else {
        previous =
            b.emit_atomic_rmw(op, m_type_uint, pointer, scope, semantics, operand);
    }
    b.emit_branch(body_end);
    b.emit_label_id(body_end);
    b.emit_branch(merge);
    b.emit_label_id(outside);
    b.emit_branch(merge);
    b.emit_label_id(merge);
    return b.emit_phi(m_type_uint,
                      {{previous, body_end}, {m_const_u0, outside}});
}

void DxbcTranslator::typed_raw_store(u32 slot, u32 element, u32 texel,
                                     u32 return_type) {
    (void)return_type;
    auto& b = m_builder;
    // One out-of-line function per side buffer (emit_typed_raw_helpers),
    // which reads the entry's words itself.
    u32 side = 0;
    u32 base = 0;
    if (!typed_raw_entry(true, slot, side, base)) return;
    (void)b.emit_function_call(m_type_void, typed_raw_store_function(side),
                               {base, element, texel});
}

bool DxbcTranslator::typed_raw_entry(bool uav, u32 slot, u32& variable, u32& base) {
    const u32 table = uav ? m_uav_typed_bias_var : m_srv_typed_bias_var;
    if (table == 0) return false;
    const u32 index = descriptor_slot_index(uav, slot);
    if (index == 0) return false;
    u32 stride = kTypedBufferEntryWords;
    variable = table;
    if (heap_window_key(uav, slot)) {
        // The heap window's side buffer, at the same word offsets
        // (kDescriptorHeapWindowSideWords per slot); made by its first read.
        if (m_heap_window_side_var == 0) (void)typed_raw_word(uav, slot, 0);
        variable = m_heap_window_side_var;
        stride = kDescriptorHeapWindowSideWords;
    }
    base = m_builder.emit_imul(m_type_uint, index,
                               m_builder.emit_constant_int(m_type_uint, stride));
    return variable != 0;
}

u32 DxbcTranslator::typed_raw_store_function(u32 variable) {
    for (const auto& [v, fn] : m_typed_raw_store_fns) {
        if (v == variable) return fn;
    }
    m_typed_raw_store_fns.emplace_back(variable, m_builder.allocate_id());
    return m_typed_raw_store_fns.back().second;
}

u32 DxbcTranslator::typed_raw_srv_mapping_function() {
    if (m_typed_raw_srv_mapping_fn == 0) {
        m_typed_raw_srv_mapping_fn = m_builder.allocate_id();
    }
    return m_typed_raw_srv_mapping_fn;
}

// The raw typed load and store conversions, once each per translation and
// kept out of line by spirv_to_msl (vitreoTypedRaw*). The per-channel format
// decode is a few hundred SPIR-V instructions; inlined at every ld /
// ld_uav_typed / store_uav_typed, a compute shader with hundreds of typed UAV
// accesses became megabytes of MSL and its Metal compile took seconds. A
// load's parameters are the side-buffer entry words the call site loaded; the
// call site keeps the view-bounds test of a load and an SRV's component
// mapping.
bool DxbcTranslator::emit_typed_raw_helpers() {
    if (m_typed_raw_load_fn != 0) emit_typed_raw_load_helper(m_typed_raw_load_fn);
    for (usize i = 0; i < m_typed_raw_store_fns.size(); ++i) {
        emit_typed_raw_store_helper(m_typed_raw_store_fns[i].first,
                                    m_typed_raw_store_fns[i].second, i);
    }
    if (m_typed_raw_srv_mapping_fn != 0) emit_typed_raw_srv_mapping_helper();
    return true;
}

// Learn (D3D12_SHADER_COMPONENT_MAPPING): an SRV's Shader4ComponentMapping
// picks each returned component from the view's R, G, B, A (0-3) or forces
// 0 (4) or 1 (5), three bits per component from bit 0. Word 7 holds it (the
// default mapping when the view has none), applied to every value the view
// returns, as the texture path's swizzle is.
// (value bits, mapping, the bits of 1 in the return type) -> mapped bits.
void DxbcTranslator::emit_typed_raw_srv_mapping_helper() {
    auto& b = m_builder;
    const auto cu = [&](u32 v) { return b.emit_constant_int(m_type_uint, v); };
    const u32 function_type = b.emit_type_function(
        m_type_uvec4, {m_type_uvec4, m_type_uint, m_type_uint});
    // FunctionControl DontInline (2).
    b.emit_function_id(m_typed_raw_srv_mapping_fn, m_type_uvec4, function_type, 2u);
    b.emit_name(m_typed_raw_srv_mapping_fn, "vitreoTypedRawSrvMapping");
    const u32 bits = b.emit_function_parameter(m_type_uvec4);
    const u32 mapping = b.emit_function_parameter(m_type_uint);
    const u32 one = b.emit_function_parameter(m_type_uint);
    (void)b.emit_label();
    std::array<u32, 4> source{};
    for (u32 c = 0; c < 4; ++c) {
        source[c] = b.emit_composite_extract(m_type_uint, bits, {c});
    }
    std::array<u32, 4> mapped{};
    for (u32 c = 0; c < 4; ++c) {
        const u32 select = b.emit_bitwise_and(
            m_type_uint, b.emit_shift_right_logical(m_type_uint, mapping, cu(3 * c)),
            cu(7));
        const auto is = [&](u32 v) {
            return b.emit_integer_compare(SpvOp::OpIEqual, m_type_bool, select, cu(v));
        };
        u32 picked = m_const_u0;  // FORCE_VALUE_0 (4)
        picked = b.emit_select(m_type_uint, is(5u), one, picked);
        for (u32 from = 0; from < 4; ++from) {
            picked = b.emit_select(m_type_uint, is(from), source[from], picked);
        }
        mapped[c] = picked;
    }
    b.emit_return_value(b.emit_composite_construct(
        m_type_uvec4, {mapped[0], mapped[1], mapped[2], mapped[3]}));
    b.emit_function_end();
}

// (address low, address high, element bytes, channels R and G, B and A, word 7,
// element, the missing alpha's bits) -> the element's four channels as uint
// bits.
void DxbcTranslator::emit_typed_raw_load_helper(u32 function) {
    auto& b = m_builder;
    const auto cu = [&](u32 v) { return b.emit_constant_int(m_type_uint, v); };
    const auto cf = [&](float v) { return b.emit_constant_float(m_type_float, v); };
    const u32 function_type = b.emit_type_function(
        m_type_uvec4, std::vector<u32>(8, m_type_uint));
    // FunctionControl DontInline (2).
    b.emit_function_id(function, m_type_uvec4, function_type, 2u);
    b.emit_name(function, "vitreoTypedRawLoad");
    const u32 p_lo = b.emit_function_parameter(m_type_uint);
    const u32 p_hi = b.emit_function_parameter(m_type_uint);
    const u32 p_element_bytes = b.emit_function_parameter(m_type_uint);
    const u32 p_channels01 = b.emit_function_parameter(m_type_uint);
    const u32 p_channels23 = b.emit_function_parameter(m_type_uint);
    const u32 p_word7 = b.emit_function_parameter(m_type_uint);
    const u32 p_element = b.emit_function_parameter(m_type_uint);
    const u32 p_missing_alpha = b.emit_function_parameter(m_type_uint);
    (void)b.emit_label();
    const u32 element_bytes = p_element_bytes;
    if (m_type_add_carry == 0) {
        m_type_add_carry = b.emit_type_struct({m_type_uint, m_type_uint});
        m_builder.set_section(SpirvBuilder::Section::Functions);
    }
    const u32 product = b.emit_umul_extended(m_type_add_carry, p_element,
                                             element_bytes);
    const u32 base_lo = b.emit_composite_extract(m_type_uint, product, {0});
    const u32 base_hi = b.emit_composite_extract(m_type_uint, product, {1});

    // Aligned, full-width FLOAT, UINT and SINT channels already have the
    // register bit representation. Keep the caller's bounds check and SRV
    // mapping, and read only the channels actually present in the view.
    const u32 register_bits = b.emit_inotequal(
        m_type_bool, b.emit_bitwise_and(m_type_uint, p_word7, cu(kTypedRawRegisterBits)),
        m_const_u0);
    const u32 convert_block = b.allocate_id();
    const u32 direct_block = b.allocate_id();
    const u32 no_direct_match = b.allocate_id();
    std::vector<std::pair<u32, u32>> targets;
    for (u32 channels = 1; channels <= 4; ++channels) {
        targets.emplace_back(channels * 4u, b.allocate_id());
    }
    b.emit_selection_merge(convert_block);
    b.emit_branch_conditional(register_bits, direct_block, convert_block);
    b.emit_label_id(direct_block);
    b.emit_selection_merge(no_direct_match);
    b.emit_switch(element_bytes, no_direct_match, targets);
    for (const auto& [bytes, target] : targets) {
        b.emit_label_id(target);
        const u32 channels = bytes / 4u;
        const u32 alignment = channels == 3 ? 4u : bytes;
        const u32 aligned = b.emit_integer_compare(
            SpvOp::OpIEqual, m_type_bool,
            b.emit_bitwise_and(m_type_uint, p_lo, cu(alignment - 1u)), m_const_u0);
        const u32 read = b.allocate_id();
        const u32 next = b.allocate_id();
        b.emit_selection_merge(next);
        b.emit_branch_conditional(aligned, read, next);
        b.emit_label_id(read);
        if (channels == 4 || channels == 2) {
            const u32 type = channels == 4 ? m_type_uvec4 : m_type_uvec2;
            const u32 pointer_type = b.emit_type_pointer(SpvStorageClass::PhysicalStorageBuffer, type);
            const u32 pointer = typed_raw_pointer_at(p_lo, p_hi, base_lo, base_hi, pointer_type);
            const u32 bits = b.emit_load_aligned(type, pointer, alignment);
            b.emit_return_value(channels == 4 ? bits : b.emit_composite_construct(m_type_uvec4, {
                b.emit_composite_extract(m_type_uint, bits, {0}),
                b.emit_composite_extract(m_type_uint, bits, {1}), m_const_u0, p_missing_alpha,
            }));
        } else {
            // A three-channel view can end exactly 12 bytes after its
            // address. Loading a vector padded to 16 bytes can overread.
            std::array<u32, 4> bits{m_const_u0, m_const_u0, m_const_u0, p_missing_alpha};
            for (u32 c = 0; c < channels; ++c) {
                const u32 lo = c == 0 ? base_lo : b.emit_iadd(m_type_uint, base_lo, cu(c * 4u));
                const u32 hi = c == 0 ? base_hi : b.emit_iadd(m_type_uint, base_hi,
                    b.emit_select(m_type_uint, b.emit_integer_compare(
                        SpvOp::OpULessThan, m_type_bool, lo, base_lo), cu(1), m_const_u0));
                bits[c] = b.emit_load_aligned(m_type_uint, typed_raw_pointer_at(p_lo, p_hi, lo, hi), 4);
            }
            b.emit_return_value(b.emit_composite_construct(
                m_type_uvec4, {bits[0], bits[1], bits[2], bits[3]}));
        }
        b.emit_label_id(next);
        b.emit_branch(no_direct_match);
    }
    b.emit_label_id(no_direct_match);
    b.emit_branch(convert_block);
    b.emit_label_id(convert_block);

    // The element's first word, and its others when it has them. A channel
    // never crosses a word: elements of one or two bytes sit inside one
    // word, wider ones are multiples of four bytes.
    const u32 first = b.allocate_id();
    b.emit(SpvOp::OpIAddCarry, {m_type_add_carry, first, p_lo, base_lo});
    const u32 first_lo = b.emit_composite_extract(m_type_uint, first, {0});
    const u32 first_hi = b.emit_iadd(
        m_type_uint, b.emit_iadd(m_type_uint, p_hi, base_hi),
        b.emit_composite_extract(m_type_uint, first, {1}));
    const u32 word_lo = b.emit_bitwise_and(m_type_uint, first_lo, cu(~3u));
    const u32 start_bits = b.emit_shift_left_logical(
        m_type_uint, b.emit_bitwise_and(m_type_uint, first_lo, cu(3)), cu(3));
    const u32 first_word = b.emit_bitcast(
        m_type_ptr_physical_uint,
        b.emit_composite_construct(m_type_uvec2, {word_lo, first_hi}));
    const auto load_word = [&](u32 w) {
        const u32 index = cu(w);
        const u32 pointer = b.allocate_id();
        // A constant is written to its own section and the builder stays there.
        b.set_section(SpirvBuilder::Section::Functions);
        b.emit(SpvOp::OpPtrAccessChain,
               {m_type_ptr_physical_uint, pointer, first_word, index});
        return b.emit_load_aligned(m_type_uint, pointer, 4);
    };
    const u32 word0 = b.emit_shift_right_logical(m_type_uint, load_word(0), start_bits);
    // Word @p w when the element reaches it, else 0. Ends in a new block.
    const auto optional_word = [&](u32 w) {
        const u32 before = b.allocate_id();
        const u32 read = b.allocate_id();
        const u32 read_end = b.allocate_id();
        const u32 merge = b.allocate_id();
        b.emit_branch(before);
        b.emit_label_id(before);
        const u32 present = b.emit_integer_compare(
            SpvOp::OpULessThan, m_type_bool, cu(w * 4u), element_bytes);
        b.emit_selection_merge(merge);
        b.emit_branch_conditional(present, read, merge);
        b.emit_label_id(read);
        const u32 word = load_word(w);
        b.emit_branch(read_end);
        b.emit_label_id(read_end);
        b.emit_branch(merge);
        b.emit_label_id(merge);
        return b.emit_phi(m_type_uint, {{word, read_end}, {m_const_u0, before}});
    };
    const u32 word1 = optional_word(1);

    // The conversion the element's channels share: the present ones are all
    // of one kind (FLOAT11 and FLOAT10 convert alike), an absent one's is 0.
    std::array<u32, 4> descs{};
    std::array<u32, 4> absent{};
    const std::array<u32, 2> channel_words{p_channels01, p_channels23};
    u32 kind = 0;
    for (u32 c = 0; c < 4; ++c) {
        const u32 packed = channel_words[c / 2];
        descs[c] = (c & 1u) == 0
            ? b.emit_bitwise_and(m_type_uint, packed, cu(kChannelMask))
            : b.emit_shift_right_logical(m_type_uint, packed, cu(16));
        absent[c] = b.emit_integer_compare(
            SpvOp::OpIEqual, m_type_bool,
            b.emit_bitwise_and(m_type_uint, descs[c], cu(0x3Fu << 7)), m_const_u0);
        const u32 channel_kind = b.emit_shift_right_logical(m_type_uint, descs[c], cu(13));
        kind = c == 0 ? channel_kind
                      : b.emit_ext_inst(m_type_uint, m_glsl_std450, 41u /* UMax */,
                                        {kind, channel_kind});
    }
    const u32 shared_exponent = b.emit_inotequal(
        m_type_bool, b.emit_bitwise_and(m_type_uint, p_word7, cu(kTypedRawSharedExponent)),
        m_const_u0);
    // D3D11.3 19.1.3.3: a component the format lacks reads 0, alpha 1.
    const auto return_channels = [&](const std::array<u32, 4>& bits) {
        std::array<u32, 4> out{};
        for (u32 c = 0; c < 4; ++c) {
            out[c] = b.emit_select(m_type_uint, absent[c],
                                   c == 3 ? p_missing_alpha : m_const_u0, bits[c]);
        }
        b.emit_return_value(
            b.emit_composite_construct(m_type_uvec4, {out[0], out[1], out[2], out[3]}));
    };

    // FLOAT16 channels are the element's halves in order.
    const u32 half_block = b.allocate_id();
    const u32 other_block = b.allocate_id();
    const u32 halves_kind = b.emit_integer_compare(
        SpvOp::OpIEqual, m_type_bool, kind, cu(static_cast<u32>(TypedRawKind::Float16)));
    b.emit_selection_merge(other_block);
    b.emit_branch_conditional(halves_kind, half_block, other_block);
    b.emit_label_id(half_block);
    {
        std::array<u32, 4> bits{};
        for (u32 w = 0; w < 2; ++w) {
            const u32 pair = b.emit_ext_inst(m_type_vec2, m_glsl_std450,
                                             kGlslStd450UnpackHalf2x16, {w == 0 ? word0 : word1});
            for (u32 c = 0; c < 2; ++c) {
                bits[w * 2u + c] = b.emit_bitcast(
                    m_type_uint, b.emit_composite_extract(m_type_float, pair, {c}));
            }
        }
        return_channels(bits);
    }
    b.emit_label_id(other_block);

    // Each channel's word. Words 2 and 3 exist only for 32-bit channels at an
    // address their element's own size does not divide.
    struct Channel {
        u32 width;
        u32 word;
        u32 shift;
    };
    std::array<Channel, 4> channels{};
    std::array<u32, 4> at{};
    for (u32 c = 0; c < 4; ++c) {
        const u32 bit = b.emit_bitwise_and(m_type_uint, descs[c], cu(0x7F));
        at[c] = b.emit_shift_right_logical(m_type_uint, bit, cu(5));
        channels[c].shift = b.emit_bitwise_and(m_type_uint, bit, cu(31));
        channels[c].width = b.emit_select(
            m_type_uint, absent[c], cu(1),
            b.emit_bitwise_and(m_type_uint,
                               b.emit_shift_right_logical(m_type_uint, descs[c], cu(7)),
                               cu(0x3F)));
    }
    const auto choose = [&](u32 c, std::span<const u32> words) {
        u32 word = words.back();
        for (usize w = words.size() - 1; w-- > 0;) {
            word = b.emit_select(
                m_type_uint,
                b.emit_integer_compare(SpvOp::OpIEqual, m_type_bool, at[c],
                                       cu(static_cast<u32>(w))),
                words[w], word);
        }
        return word;
    };
    const u32 wide_block = b.allocate_id();
    const u32 wide_end = b.allocate_id();
    const u32 narrow_block = b.allocate_id();
    const u32 chosen = b.allocate_id();
    const u32 wide = b.emit_integer_compare(SpvOp::OpULessThan, m_type_bool, cu(8),
                                            element_bytes);
    b.emit_selection_merge(chosen);
    b.emit_branch_conditional(wide, wide_block, narrow_block);
    b.emit_label_id(wide_block);
    const u32 word2 = load_word(2);
    const std::array<u32, 4> wide_words{word0, word1, word2, optional_word(3)};
    std::array<u32, 4> from_wide{};
    for (u32 c = 0; c < 4; ++c) from_wide[c] = choose(c, wide_words);
    b.emit_branch(wide_end);
    b.emit_label_id(wide_end);
    b.emit_branch(chosen);
    b.emit_label_id(narrow_block);
    std::array<u32, 4> from_narrow{};
    for (u32 c = 0; c < 4; ++c) {
        from_narrow[c] = choose(c, std::span(wide_words).first(2));
    }
    b.emit_branch(chosen);
    b.emit_label_id(chosen);
    for (u32 c = 0; c < 4; ++c) {
        channels[c].word = b.emit_phi(
            m_type_uint, {{from_wide[c], wide_end}, {from_narrow[c], narrow_block}});
    }

    // Shifts, not bit-field extracts: with a width that is not a constant
    // those cost the GPU more. Each conversion computes only what it uses.
    const auto unused_bits = [&](const Channel& channel) {
        return b.emit_isub(m_type_uint, cu(32), channel.width);
    };
    const auto ones = [&](const Channel& channel) {
        return b.emit_shift_right_logical(m_type_uint, cu(~0u), unused_bits(channel));
    };
    const auto code = [&](const Channel& channel) {
        return b.emit_bitwise_and(
            m_type_uint,
            b.emit_shift_right_logical(m_type_uint, channel.word, channel.shift),
            ones(channel));
    };
    const auto sign_extended = [&](const Channel& channel) {
        const u32 unused = unused_bits(channel);
        return b.emit_shift_right_arithmetic(
            m_type_uint,
            b.emit_shift_left_logical(m_type_uint, channel.word,
                                      b.emit_isub(m_type_uint, unused, channel.shift)),
            unused);
    };
    // c / d rounded to the nearest float: the quotient from the reciprocal,
    // then one residual step with fused multiply-adds (the device's division
    // is not correctly rounded; the texture path's conversion is). Exact for
    // the integer codes and divisors here.
    const auto quotient = [&](u32 c, u32 d) {
        const u32 r = b.emit_fdiv(m_type_float, cf(1.0f), d);
        const u32 q = b.emit_fmul(m_type_float, c, r);
        const u32 e = b.emit_ext_inst(
            m_type_float, m_glsl_std450, kGlslStd450Fma,
            {b.emit_fnegate(m_type_float, q), d, c});
        return b.emit_ext_inst(m_type_float, m_glsl_std450, kGlslStd450Fma,
                               {e, r, q});
    };
    // UNORM: code / (2^n - 1).
    const auto unorm = [&](const Channel& channel) {
        return b.emit_bitcast(
            m_type_uint, quotient(b.emit_convert_u_to_f(m_type_float, code(channel)),
                                  b.emit_convert_u_to_f(m_type_float, ones(channel))));
    };
    // SNORM: code / (2^(n-1) - 1), the most negative code clamped to -1.
    const auto snorm = [&](const Channel& channel) {
        const u32 scale = b.emit_convert_u_to_f(
            m_type_float, b.emit_shift_right_logical(m_type_uint, ones(channel), cu(1)));
        const u32 value = b.emit_convert_s_to_f(
            m_type_float, b.emit_bitcast(m_type_int, sign_extended(channel)));
        return b.emit_bitcast(
            m_type_uint, b.emit_ext_inst(m_type_float, m_glsl_std450, kGlslStd450FMax,
                                         {quotient(value, scale), cf(-1.0f)}));
    };
    // FLOAT11 / FLOAT10: 5 exponent bits (bias 15), 6 or 5 mantissa bits.
    const auto small_float = [&](const Channel& channel) {
        const u32 raw = code(channel);
        const u32 mbits = b.emit_isub(m_type_uint, channel.width, cu(5));
        const u32 exponent = b.emit_shift_right_logical(m_type_uint, raw, mbits);
        const u32 mantissa = b.emit_bitwise_and(
            m_type_uint, raw,
            b.emit_isub(m_type_uint, b.emit_shift_left_logical(m_type_uint, cu(1), mbits),
                        cu(1)));
        const u32 mantissa_up = b.emit_shift_left_logical(
            m_type_uint, mantissa, b.emit_isub(m_type_uint, cu(23), mbits));
        const u32 normal = b.emit_bitwise_or(
            m_type_uint,
            b.emit_shift_left_logical(
                m_type_uint, b.emit_iadd(m_type_uint, exponent, cu(112)), cu(23)),
            mantissa_up);
        const u32 denormal = b.emit_bitcast(
            m_type_uint,
            b.emit_ext_inst(
                m_type_float, m_glsl_std450, 53u /* Ldexp */,
                {b.emit_convert_u_to_f(m_type_float, mantissa),
                 b.emit_snegate(m_type_int,
                                b.emit_bitcast(m_type_int,
                                               b.emit_iadd(m_type_uint, mbits, cu(14))))}));
        const u32 special = b.emit_bitwise_or(m_type_uint, cu(0x7F800000u), mantissa_up);
        return b.emit_select(
            m_type_uint,
            b.emit_integer_compare(SpvOp::OpIEqual, m_type_bool, exponent, m_const_u0),
            denormal,
            b.emit_select(m_type_uint,
                          b.emit_integer_compare(SpvOp::OpIEqual, m_type_bool, exponent,
                                                 cu(31)),
                          special, normal));
    };
    // R9G9B9E5_SHAREDEXP (kTypedRawSharedExponent): no sign, no implied one;
    // mantissa * 2^(e - 15 - 9) for the 5-bit exponent e in bits 27-31 (Learn
    // DXGI_FORMAT: a 5-bit biased (15) exponent shared by three 9-bit
    // mantissas).
    const auto shared = [&](const Channel& channel) {
        const u32 exponent = b.emit_bitcast(
            m_type_int, b.emit_shift_right_logical(m_type_uint, word0, cu(27)));
        return b.emit_bitcast(
            m_type_uint,
            b.emit_ext_inst(m_type_float, m_glsl_std450, 53u /* Ldexp */,
                            {b.emit_convert_u_to_f(m_type_float, code(channel)),
                             b.emit_isub(m_type_int, exponent,
                                         b.emit_constant_int(m_type_int, 24u))}));
    };

    // The format is the view's, the same for a whole draw: one branch to its
    // conversion. UINT and FLOAT channels are their bits.
    constexpr u32 kSharedExponentCase = 8u;
    const u32 selector =
        b.emit_select(m_type_uint, shared_exponent, cu(kSharedExponentCase), kind);
    const std::array<std::pair<u32, std::function<u32(const Channel&)>>, 6> conversions{{
        {static_cast<u32>(TypedRawKind::Unorm), unorm},
        {static_cast<u32>(TypedRawKind::Snorm), snorm},
        {static_cast<u32>(TypedRawKind::Sint), sign_extended},
        {static_cast<u32>(TypedRawKind::Float11), small_float},
        {static_cast<u32>(TypedRawKind::Float10), small_float},
        {kSharedExponentCase, shared},
    }};
    const u32 plain_block = b.allocate_id();
    const u32 converted = b.allocate_id();
    std::vector<std::pair<u32, u32>> cases;
    for (const auto& [value, convert] : conversions) cases.emplace_back(value, b.allocate_id());
    b.emit_selection_merge(converted);
    b.emit_switch(selector, plain_block, cases);
    b.emit_label_id(plain_block);
    std::array<std::vector<std::pair<u32, u32>>, 4> values{};
    for (u32 c = 0; c < 4; ++c) values[c].emplace_back(code(channels[c]), plain_block);
    b.emit_branch(converted);
    for (usize k = 0; k < conversions.size(); ++k) {
        b.emit_label_id(cases[k].second);
        for (u32 c = 0; c < 4; ++c) {
            values[c].emplace_back(conversions[k].second(channels[c]), cases[k].second);
        }
        b.emit_branch(converted);
    }
    b.emit_label_id(converted);
    std::array<u32, 4> components{};
    for (u32 c = 0; c < 4; ++c) components[c] = b.emit_phi(m_type_uint, values[c]);
    return_channels(components);
    b.emit_function_end();
}

// (entry base word, element, texel bits); the entry's words read from
// @p variable; an element past the view writes nothing.
void DxbcTranslator::emit_typed_raw_store_helper(u32 variable, u32 function,
                                                 usize index) {
    auto& b = m_builder;
    const auto cu = [&](u32 v) { return b.emit_constant_int(m_type_uint, v); };
    const auto cf = [&](float v) { return b.emit_constant_float(m_type_float, v); };
    const u32 function_type = b.emit_type_function(
        m_type_void, {m_type_uint, m_type_uint, m_type_uvec4});
    // FunctionControl DontInline (2).
    b.emit_function_id(function, m_type_void, function_type, 2u);
    b.emit_name(function, "vitreoTypedRawStore" + std::to_string(index));
    const u32 p_base = b.emit_function_parameter(m_type_uint);
    const u32 p_element = b.emit_function_parameter(m_type_uint);
    const u32 p_texel = b.emit_function_parameter(m_type_uvec4);
    (void)b.emit_label();
    const auto entry_word = [&](u32 w) {
        return b.emit_load(
            m_type_uint,
            b.emit_access_chain(m_type_ptr_storage_buffer_uint, variable,
                                {m_const_u0, b.emit_iadd(m_type_uint, p_base, cu(w))}));
    };
    const u32 p_count = entry_word(3);
    const u32 p_lo = entry_word(1);
    const u32 p_hi = entry_word(2);
    const u32 p_element_bytes = entry_word(4);
    const u32 p_channels01 = entry_word(5);
    const u32 p_channels23 = entry_word(6);
    // Learn store_uav_typed: an element past the view writes nothing.
    const u32 in_view = b.emit_integer_compare(
        SpvOp::OpULessThan, m_type_bool, p_element, p_count);
    const u32 write_block = b.allocate_id();
    const u32 merge = b.allocate_id();
    b.emit_selection_merge(merge);
    b.emit_branch_conditional(in_view, write_block, merge);
    b.emit_label_id(write_block);

    const u32 element_bytes = p_element_bytes;
    if (m_type_add_carry == 0) {
        m_type_add_carry = b.emit_type_struct({m_type_uint, m_type_uint});
        m_builder.set_section(SpirvBuilder::Section::Functions);
    }
    const u32 product = b.emit_umul_extended(m_type_add_carry, p_element,
                                             element_bytes);
    const u32 base_lo = b.emit_composite_extract(m_type_uint, product, {0});
    const u32 base_hi = b.emit_composite_extract(m_type_uint, product, {1});
    // The word the element starts in, and its first bit there: a view of one
    // or two byte elements may start inside a word.
    const u32 first = b.allocate_id();
    b.emit(SpvOp::OpIAddCarry, {m_type_add_carry, first, p_lo, base_lo});
    const u32 first_lo = b.emit_composite_extract(m_type_uint, first, {0});
    const u32 first_hi = b.emit_iadd(
        m_type_uint, b.emit_iadd(m_type_uint, p_hi, base_hi),
        b.emit_composite_extract(m_type_uint, first, {1}));
    const u32 word_lo = b.emit_bitwise_and(m_type_uint, first_lo, cu(~3u));
    const u32 start_bits = b.emit_shift_left_logical(
        m_type_uint, b.emit_bitwise_and(m_type_uint, first_lo, cu(3)), cu(3));
    const std::array<u32, 2> channel_words{p_channels01, p_channels23};
    const u32 scope = cu(1u);      // Device
    const u32 semantics = cu(0u);  // Relaxed
    struct ChannelWrite {
        u32 bit;
        u32 mask;
        u32 field;
    };
    std::array<ChannelWrite, 4> writes{};
    for (u32 c = 0; c < 4; ++c) {
        const u32 packed = channel_words[c / 2];
        const u32 desc =
            (c & 1u) == 0
                ? b.emit_bitwise_and(m_type_uint, packed, cu(kChannelMask))
                : b.emit_shift_right_logical(m_type_uint, packed, cu(16));
        const u32 offset = b.emit_bitwise_and(m_type_uint, desc, cu(0x7F));
        const u32 width = b.emit_bitwise_and(
            m_type_uint, b.emit_shift_right_logical(m_type_uint, desc, cu(7)),
            cu(0x3F));
        const u32 kind = b.emit_bitwise_and(
            m_type_uint, b.emit_shift_right_logical(m_type_uint, desc, cu(13)),
            cu(7));
        const u32 bit = b.emit_iadd(m_type_uint, start_bits, offset);
        const u32 shift = b.emit_bitwise_and(m_type_uint, bit, cu(31));
        const u32 absent = b.emit_integer_compare(SpvOp::OpIEqual, m_type_bool,
                                                  width, m_const_u0);
        const u32 width1 = b.emit_select(m_type_uint, absent, cu(1), width);
        const u32 ones = b.emit_shift_right_logical(
            m_type_uint, cu(~0u), b.emit_isub(m_type_uint, cu(32), width1));
        const u32 value = b.emit_composite_extract(m_type_uint, p_texel, {c});
        const u32 f = b.emit_bitcast(m_type_float, value);
        const u32 nan = b.emit_is_nan(m_type_bool, f);
        const u32 f0 = b.emit_select(m_type_float, nan, cf(0.0f), f);
        // UNORM: clamp to [0, 1], scale, round to the nearest code.
        const u32 unorm = b.emit_convert_f_to_u(
            m_type_uint,
            b.emit_ext_inst(
                m_type_float, m_glsl_std450, kGlslStd450Floor,
                {b.emit_fadd(
                    m_type_float,
                    b.emit_fmul(m_type_float,
                                b.emit_ext_inst(m_type_float, m_glsl_std450,
                                                43u /* FClamp */,
                                                {f0, cf(0.0f), cf(1.0f)}),
                                b.emit_convert_u_to_f(m_type_float, ones)),
                    cf(0.5f))}));
        // SNORM: clamp to [-1, 1], scale by 2^(n-1) - 1, round to nearest.
        const u32 half_range =
            b.emit_shift_right_logical(m_type_uint, ones, cu(1));
        const u32 scaled = b.emit_fmul(
            m_type_float,
            b.emit_ext_inst(m_type_float, m_glsl_std450, 43u /* FClamp */,
                            {f0, cf(-1.0f), cf(1.0f)}),
            b.emit_convert_u_to_f(m_type_float, half_range));
        const u32 rounded = b.emit_ext_inst(
            m_type_float, m_glsl_std450, kGlslStd450Trunc,
            {b.emit_fadd(m_type_float, scaled,
                         b.emit_select(m_type_float,
                                       b.emit_ford_lt(m_type_bool, scaled,
                                                      cf(0.0f)),
                                       cf(-0.5f), cf(0.5f)))});
        const u32 snorm = b.emit_bitcast(
            m_type_uint, b.emit_convert_f_to_s(m_type_int, rounded));
        // UINT / SINT to fewer bits clamp (D3D11.3 3.2.3.13).
        const u32 uint_v = b.emit_ext_inst(m_type_uint, m_glsl_std450,
                                           38u /* UMin */, {value, ones});
        const u32 smax = b.emit_bitcast(m_type_int, half_range);
        const u32 smin = b.emit_snegate(
            m_type_int, b.emit_iadd(m_type_int, smax,
                                    b.emit_constant_int(m_type_int, 1u)));
        const u32 sint_v = b.emit_bitcast(
            m_type_uint,
            b.emit_ext_inst(m_type_int, m_glsl_std450, 45u /* SClamp */,
                            {b.emit_bitcast(m_type_int, value), smin, smax}));
        const u32 half = b.emit_ext_inst(
            m_type_uint, m_glsl_std450, kGlslStd450PackHalf2x16,
            {b.emit_composite_construct(m_type_vec2, {f, cf(0.0f)})});
        // FLOAT11 / FLOAT10: no sign (negative stores 0), round toward zero,
        // past the largest finite value the largest finite value; Inf and NaN
        // keep their encodings.
        const u32 mbits = b.emit_isub(m_type_uint, width1, cu(5));
        const u32 mmask = b.emit_isub(
            m_type_uint, b.emit_shift_left_logical(m_type_uint, cu(1), mbits),
            cu(1));
        const u32 positive = b.emit_ext_inst(m_type_float, m_glsl_std450,
                                             kGlslStd450FMax, {f, cf(0.0f)});
        const u32 pbits = b.emit_bitcast(m_type_uint, positive);
        const u32 biased = b.emit_bitcast(
            m_type_int, b.emit_shift_right_logical(m_type_uint, pbits, cu(23)));
        const u32 exponent = b.emit_isub(m_type_int, biased,
                                         b.emit_constant_int(m_type_int, 112u));
        const u32 normal = b.emit_bitwise_or(
            m_type_uint,
            b.emit_shift_left_logical(m_type_uint,
                                      b.emit_bitcast(m_type_uint, exponent),
                                      mbits),
            b.emit_shift_right_logical(
                m_type_uint, b.emit_bitwise_and(m_type_uint, pbits, cu(0x7FFFFF)),
                b.emit_isub(m_type_uint, cu(23), mbits)));
        const u32 denormal = b.emit_ext_inst(
            m_type_uint, m_glsl_std450, 38u /* UMin */,
            {b.emit_convert_f_to_u(
                 m_type_uint,
                 b.emit_ext_inst(m_type_float, m_glsl_std450, 53u /* Ldexp */,
                                 {positive,
                                  b.emit_bitcast(m_type_int,
                                                 b.emit_iadd(m_type_uint, mbits,
                                                             cu(14)))})),
             mmask});
        const u32 max_finite = b.emit_bitwise_or(
            m_type_uint, b.emit_shift_left_logical(m_type_uint, cu(30), mbits),
            mmask);
        const u32 infinity = b.emit_shift_left_logical(m_type_uint, cu(31), mbits);
        u32 small_float = b.emit_select(
            m_type_uint,
            b.emit_integer_compare(SpvOp::OpSLessThanEqual, m_type_bool,
                                   exponent,
                                   b.emit_constant_int(m_type_int, 0u)),
            denormal,
            b.emit_select(m_type_uint,
                          b.emit_integer_compare(
                              SpvOp::OpSGreaterThanEqual, m_type_bool, exponent,
                              b.emit_constant_int(m_type_int, 31u)),
                          max_finite, normal));
        small_float = b.emit_select(
            m_type_uint,
            b.emit_integer_compare(SpvOp::OpIEqual, m_type_bool, pbits,
                                   cu(0x7F800000u)),
            infinity, small_float);
        small_float = b.emit_select(
            m_type_uint, nan, b.emit_bitwise_or(m_type_uint, infinity, mmask),
            small_float);
        const auto is_kind = [&](TypedRawKind k) {
            return b.emit_integer_compare(SpvOp::OpIEqual, m_type_bool, kind,
                                          cu(static_cast<u32>(k)));
        };
        u32 code = small_float;
        code = b.emit_select(m_type_uint, is_kind(TypedRawKind::Float16), half,
                             code);
        code = b.emit_select(m_type_uint, is_kind(TypedRawKind::Float), value,
                             code);
        code = b.emit_select(m_type_uint, is_kind(TypedRawKind::Sint), sint_v,
                             code);
        code = b.emit_select(m_type_uint, is_kind(TypedRawKind::Uint), uint_v,
                             code);
        code = b.emit_select(m_type_uint, is_kind(TypedRawKind::Snorm), snorm,
                             code);
        code = b.emit_select(m_type_uint, is_kind(TypedRawKind::Unorm), unorm,
                             code);
        const u32 mask = b.emit_select(
            m_type_uint, absent, m_const_u0,
            b.emit_shift_left_logical(m_type_uint, ones, shift));
        const u32 field = b.emit_bitwise_and(
            m_type_uint,
            b.emit_shift_left_logical(
                m_type_uint, b.emit_bitwise_and(m_type_uint, code, ones), shift),
            mask);
        writes[c] = {bit, mask, field};
    }
    // Keep the unrelated bits even if another invocation writes a
    // neighbouring subword element between the two relaxed atomics.
    const auto store_masked = [&](u32 pointer, u32 mask, u32 field) {
        (void)b.emit_atomic_rmw(SpvOp::OpAtomicAnd, m_type_uint, pointer, scope,
                                semantics, b.emit_not(m_type_uint, mask));
        (void)b.emit_atomic_rmw(SpvOp::OpAtomicOr, m_type_uint, pointer, scope,
                                semantics, field);
    };
    const auto equal = [&](u32 lhs, u32 rhs) {
        return b.emit_integer_compare(SpvOp::OpIEqual, m_type_bool, lhs, rhs);
    };
    // Layout supplies nonoverlapping fields within each element. A view
    // starts at a multiple of its element's size: elements of 1, 2 and 4
    // bytes never cross a word.
    const u32 narrow = b.emit_logical(SpvOp::OpLogicalOr, m_type_bool,
        equal(element_bytes, cu(1)), equal(element_bytes, cu(2)));
    const u32 packed_word = b.emit_logical(SpvOp::OpLogicalOr, m_type_bool,
        narrow, equal(element_bytes, cu(4)));
    const u32 packed_block = b.allocate_id();
    const u32 channel_block = b.allocate_id();
    const u32 stored = b.allocate_id();
    b.emit_selection_merge(stored);
    b.emit_branch_conditional(packed_word, packed_block, channel_block);
    b.emit_label_id(packed_block);
    u32 mask = m_const_u0;
    u32 field = m_const_u0;
    for (const auto& write : writes) {
        mask = b.emit_bitwise_or(m_type_uint, mask, write.mask);
        field = b.emit_bitwise_or(m_type_uint, field, write.field);
    }
    const u32 pointer = typed_raw_pointer_at(word_lo, first_hi, m_const_u0, m_const_u0);
    const u32 full = equal(mask, cu(~0u));
    const u32 exchange_block = b.allocate_id();
    const u32 masked_block = b.allocate_id();
    const u32 packed_stored = b.allocate_id();
    b.emit_selection_merge(packed_stored);
    b.emit_branch_conditional(full, exchange_block, masked_block);
    b.emit_label_id(exchange_block);
    (void)b.emit_atomic_rmw(SpvOp::OpAtomicExchange, m_type_uint, pointer, scope,
                            semantics, field);
    b.emit_branch(packed_stored);
    b.emit_label_id(masked_block);
    store_masked(pointer, mask, field);
    b.emit_branch(packed_stored);
    b.emit_label_id(packed_stored);
    b.emit_branch(stored);

    b.emit_label_id(channel_block);
    for (const auto& write : writes) {
        const u32 byte = b.emit_shift_left_logical(
            m_type_uint, b.emit_shift_right_logical(m_type_uint, write.bit, cu(5)), cu(2));
        const u32 channel_pointer =
            typed_raw_pointer_at(word_lo, first_hi, byte, m_const_u0);
        store_masked(channel_pointer, write.mask, write.field);
    }
    b.emit_branch(stored);
    b.emit_label_id(stored);
    b.emit_branch(merge);
    b.emit_label_id(merge);
    b.emit_return();
    b.emit_function_end();
}

}  // namespace vitreo::graphics::dxbc_spirv_detail
