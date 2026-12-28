// SPDX-License-Identifier: LGPL-2.1-only

/// @file dxbc_to_spirv_buffer_access.cpp
/// @brief Push-block and guarded buffer access.

#include "graphics/shaders/dxbc_to_spirv_internal.hpp"

namespace vitreo::graphics::dxbc_spirv_detail {

u32 DxbcTranslator::push_block_var() {
    if (m_sampler_biases == 0) {
        m_sampler_biases = m_builder.emit_variable(
            m_type_ptr_push_sampler_biases, SpvStorageClass::PushConstant);
        m_builder.emit_name(m_sampler_biases, "vitreo_sampler_lod_biases");
    }
    return m_sampler_biases;
}

u32 DxbcTranslator::typed_buffer_entry(bool uav, u32 slot) {
    // Descriptor tables keep the packed entry in a per-slot side buffer
    // (typed_buffer_bias_buffer). The index is the table slot, the same
    // one view sizes and null flags use, so an array element reads its
    // own view.
    const u32 variable = uav ? m_uav_typed_bias_var : m_srv_typed_bias_var;
    if (variable != 0) {
        return typed_raw_word(uav, slot, 0);
    }
    if (!m_options.typed_buffer_bias ||
        slot >= (uav ? kGuardSizeUavSlots : kGuardSizeSrvSlots)) {
        return 0;
    }
    return m_builder.emit_load(
        m_type_uint,
        m_builder.emit_access_chain(
            m_type_ptr_push_uint, push_block_var(),
            {m_builder.emit_constant_int(m_type_uint, 2u),
             m_builder.emit_constant_int(
                 m_type_uint, (uav ? kGuardSizeSrvSlots : 0u) + slot)}));
}

u32 DxbcTranslator::typed_buffer_bias(u32 entry) {
    if (entry == 0) return 0;
    return m_builder.emit_bitwise_and(
        m_type_uint, entry,
        m_builder.emit_constant_int(m_type_uint, kTypedBufferBiasMask));
}

u32 DxbcTranslator::typed_buffer_out_of_view(u32 result_type, u32 return_type,
                                             u32 entry) {
    const bool integer = return_type == 4u || return_type == 3u;
    const u32 scalar_type = return_type == 4u ? m_type_uint
                          : return_type == 3u ? m_type_int
                                              : m_type_float;
    const u32 zero = integer ? m_builder.emit_constant_int(scalar_type, 0u)
                             : m_builder.emit_constant_float(m_type_float, 0.0f);
    const u32 one = integer ? m_builder.emit_constant_int(scalar_type, 1u)
                            : m_builder.emit_constant_float(m_type_float, 1.0f);
    // D3D11.3 19.1.3.3: a component the format lacks reads 0, alpha 1.
    const u32 alpha_missing = m_builder.emit_inotequal(
        m_type_bool,
        m_builder.emit_bitwise_and(
            m_type_uint, entry,
            m_builder.emit_constant_int(m_type_uint, kTypedBufferAlphaMissing)),
        m_const_u0);
    const u32 alpha = m_builder.emit_select(scalar_type, alpha_missing, one,
                                            zero);
    return m_builder.emit_composite_construct(result_type,
                                              {zero, zero, zero, alpha});
}

u32 DxbcTranslator::typed_buffer_count(u32 image, u32 bias) {
    m_builder.emit_capability(SpvCapability::ImageQuery);
    const u32 width = m_builder.emit_bitcast(
        m_type_uint, m_builder.emit_image_query_size(m_type_int, image));
    // The texture is bias + NumElements wide: the bias never exceeds it.
    return bias == 0 ? width : m_builder.emit_isub(m_type_uint, width, bias);
}

u32 DxbcTranslator::legacy_atomic_uav_load(u32 slot, u32 var, u32 element) {
    const u32 count = typed_buffer_entry(true, slot);
    const u32 in_view = m_builder.emit_integer_compare(
        SpvOp::OpULessThan, m_type_bool, element, count);
    const u32 read = m_builder.allocate_id();
    const u32 outside = m_builder.allocate_id();
    const u32 merge = m_builder.allocate_id();
    m_builder.emit_selection_merge(merge);
    m_builder.emit_branch_conditional(in_view, read, outside);
    m_builder.emit_label_id(read);
    const u32 pointer = m_builder.emit_access_chain(
        m_type_ptr_storage_buffer_uint, var, {m_const_u0, element});
    const u32 value = m_builder.emit_load(m_type_uint, pointer);
    m_builder.emit_branch(merge);
    m_builder.emit_label_id(outside);
    m_builder.emit_branch(merge);
    m_builder.emit_label_id(merge);
    const u32 x = m_builder.emit_phi(
        m_type_uint, {{value, read}, {m_const_u0, outside}});
    // R32 has no alpha channel. A bound view supplies integer one even
    // out of range; a null view returns zeros in all four components.
    const u32 alpha = m_builder.emit_select(
        m_type_uint, m_builder.emit_inotequal(m_type_bool, count, m_const_u0),
        m_builder.emit_constant_int(m_type_uint, 1u), m_const_u0);
    return m_builder.emit_bitcast(m_type_vec4,
        m_builder.emit_composite_construct(m_type_uvec4, {x, m_const_u0,
                                                         m_const_u0, alpha}));
}

u32 DxbcTranslator::load_rgb32_buffer_element(u32 image, u32 result_type,
                                              u32 return_type, u32 element,
                                              u32 bias) {
    const bool integer = return_type == 4u || return_type == 3u;
    const u32 scalar_type = return_type == 4u ? m_type_uint
                          : return_type == 3u ? m_type_int
                                              : m_type_float;
    const u32 three = m_builder.emit_constant_int(m_type_uint, 3u);
    // The view holds texels / 3 elements, after the bias's texels. Past them
    // the three stored components read 0 and the missing alpha still reads
    // 1 (measured on Windows, tools/oracle_probe/
    // d3d11_a03_rgb32_buffer_probe: "thread 5 float 0 0 0 3f800000").
    // Nothing is fetched for an element past the view (the index is tested
    // before any bias is added, so none wraps in front of it).
    const u32 texels = typed_buffer_count(image, bias);
    const u32 in_bounds = m_builder.emit_integer_compare(
        SpvOp::OpULessThan, m_type_bool, element,
        m_builder.emit_udiv(m_type_uint, texels, three));
    const u32 zero = integer ? m_builder.emit_constant_int(scalar_type, 0u)
                             : m_builder.emit_constant_float(m_type_float, 0.0f);
    // D3D11.3 19.1.3.3: a component the format lacks reads 0, alpha 1.
    const u32 one = integer ? m_builder.emit_constant_int(scalar_type, 1u)
                            : m_builder.emit_constant_float(m_type_float, 1.0f);
    const u32 read_block = m_builder.allocate_id();
    const u32 outside_block = m_builder.allocate_id();
    const u32 merge_block = m_builder.allocate_id();
    m_builder.emit_selection_merge(merge_block);
    m_builder.emit_branch_conditional(in_bounds, read_block, outside_block);
    m_builder.emit_label_id(read_block);
    u32 first = m_builder.emit_imul(m_type_uint, element, three);
    if (bias != 0) first = m_builder.emit_iadd(m_type_uint, first, bias);
    std::array<u32, 4> components{};
    for (u32 i = 0; i < 3; ++i) {
        const u32 texel = m_builder.emit_iadd(
            m_type_uint, first, m_builder.emit_constant_int(m_type_uint, i));
        components[i] = m_builder.emit_composite_extract(
            scalar_type,
            m_builder.emit_image_fetch_plain(result_type, image, texel), {0});
    }
    components[3] = one;
    const u32 read = m_builder.emit_composite_construct(
        result_type, {components[0], components[1], components[2],
                      components[3]});
    m_builder.emit_branch(merge_block);
    m_builder.emit_label_id(outside_block);
    const u32 outside =
        m_builder.emit_composite_construct(result_type, {zero, zero, zero, one});
    m_builder.emit_branch(merge_block);
    m_builder.emit_label_id(merge_block);
    return m_builder.emit_phi(result_type,
                              {{read, read_block}, {outside, outside_block}});
}

bool DxbcTranslator::guards_buffer(Sm4OperandType type) const {
    // The geometry/hull kernels and the stream-out repack are dispatched by
    // paths that bind no push block and no view-size buffer, so an unset
    // buffer 0 must not be read as sizes there.
    if (gs_as_compute() || hs_as_compute()) return false;
    if (type != Sm4OperandType::Resource &&
        type != Sm4OperandType::UnorderedAccessView) {
        return false;
    }
    if (m_options.guard_buffer_bounds) return true;
    // Descriptor-table sizes (view_size_buffer), indexed by table slot.
    return type == Sm4OperandType::Resource ? m_srv_view_size_var != 0
                                            : m_uav_view_size_var != 0;
}

bool DxbcTranslator::root_descriptor_bound(DxbcRegisterClass cls, u32 key) const {
    if (m_options.root_descriptors.empty()) return false;
    const ResourceRange* range = find_range(cls, key);
    if (range == nullptr || range->is_array) return false;
    const DxbcBindingDeclaration& d = range->resolved.declaration;
    if (d.lower != d.upper) return false;
    for (const DxbcRootDescriptor& root : m_options.root_descriptors) {
        if (root.register_class == cls && root.space == d.space &&
            root.shader_register == d.lower) {
            return true;
        }
    }
    return false;
}

bool DxbcTranslator::guards_buffer(const Sm4Operand& operand) const {
    if (!guards_buffer(operand.type)) return false;
    const DxbcRegisterClass cls = operand.type == Sm4OperandType::Resource
                                      ? DxbcRegisterClass::ShaderResource
                                      : DxbcRegisterClass::UnorderedAccess;
    return !root_descriptor_bound(cls, operand.index0);
}

u32 DxbcTranslator::volume_uav_window(u32 slot, u32 coordinate,
                                      u32& outside) {
    outside = 0;
    // The W-slice window lives in the push block, not the descriptor-table
    // view-size buffer. A table-mode shader must not grow a push block just
    // because its raw views are guarded.
    if (!m_volume_uav_slots.contains(slot) ||
        !m_options.guard_buffer_bounds || gs_as_compute() || hs_as_compute() ||
        slot >= kGuardSizeUavSlots) {
        return coordinate;
    }
    const u32 window = m_builder.emit_load(
        m_type_uint,
        m_builder.emit_access_chain(
            m_type_ptr_push_uint, push_block_var(),
            {m_builder.emit_constant_int(m_type_uint, 2u),
             m_builder.emit_constant_int(m_type_uint,
                                         kGuardSizeSrvSlots + slot)}));
    const u32 first = m_builder.emit_bitwise_and(
        m_type_uint, window, m_builder.emit_constant_int(m_type_uint, 0xFFFFu));
    const u32 size = m_builder.emit_shift_right_logical(
        m_type_uint, window,
        m_builder.emit_constant_int(m_type_uint, kVolumeUavWindowSizeShift));
    const u32 z = m_builder.emit_composite_extract(m_type_uint, coordinate, {2u});
    // 0 = the whole mip: no window.
    outside = m_builder.emit_logical(
        SpvOp::OpLogicalAnd, m_type_bool,
        m_builder.emit_inotequal(m_type_bool, window, m_const_u0),
        m_builder.emit_integer_compare(SpvOp::OpUGreaterThanEqual,
                                       m_type_bool, z, size));
    return m_builder.emit_composite_insert(
        m_type_uvec3, m_builder.emit_iadd(m_type_uint, z, first), coordinate,
        {2u});
}

u32 DxbcTranslator::buffer_word_in_bounds(bool uav, u32 slot, u32 word) {
    if ((uav ? m_uav_view_size_var : m_srv_view_size_var) != 0) {
        // 0 words is an empty or null view: every word is out of bounds.
        // (The push-block path below treats 0 as "size unknown".)
        // SPIR-V 1.4 lists every global the entry point uses. The interface
        // is collected before instructions run, and this load is the use.
        const u32 variable = uav ? m_uav_view_size_var : m_srv_view_size_var;
        if (std::find(m_entry_interface.begin(), m_entry_interface.end(),
                      variable) == m_entry_interface.end()) {
            m_entry_interface.push_back(variable);
        }
        const u32 size_words = view_size_words(uav, slot);
        if (size_words == 0) {
            return m_builder.emit_integer_compare(
                SpvOp::OpIEqual, m_type_bool, m_const_u0, m_const_u0);
        }
        return m_builder.emit_integer_compare(SpvOp::OpULessThan, m_type_bool,
                                              word, size_words);
    }
    // Every slot has its own entry: t9 is never checked against t1's view.
    // A slot past the table (u8+ from an 11.1 shader) has no entry: no check.
    if (slot >= (uav ? kGuardSizeUavSlots : kGuardSizeSrvSlots)) {
        return m_builder.emit_integer_compare(SpvOp::OpIEqual, m_type_bool,
                                              m_const_u0, m_const_u0);
    }
    const u32 index = m_builder.emit_constant_int(
        m_type_uint, (uav ? kGuardSizeSrvSlots : 0u) + slot);
    const u32 member = m_builder.emit_constant_int(m_type_uint, 2u);
    const u32 pointer = m_builder.emit_access_chain(
        m_type_ptr_push_uint, push_block_var(), {member, index});
    const u32 size_words = m_builder.emit_load(m_type_uint, pointer);
    // 0 = the frontend did not describe this slot: no check.
    const u32 unknown = m_builder.emit_integer_compare(
        SpvOp::OpIEqual, m_type_bool, size_words, m_const_u0);
    const u32 limit = m_builder.emit_select(
        m_type_uint, unknown,
        m_builder.emit_constant_int(m_type_uint, 0xFFFFFFFFu), size_words);
    return m_builder.emit_integer_compare(SpvOp::OpULessThan, m_type_bool,
                                          word, limit);
}

u32 DxbcTranslator::buffer_word_limit(bool uav, u32 slot) {
    const u32 always = m_builder.emit_constant_int(m_type_uint, 0xFFFFFFFFu);
    if ((uav ? m_uav_view_size_var : m_srv_view_size_var) != 0) {
        const u32 variable = uav ? m_uav_view_size_var : m_srv_view_size_var;
        if (std::find(m_entry_interface.begin(), m_entry_interface.end(),
                      variable) == m_entry_interface.end()) {
            m_entry_interface.push_back(variable);
        }
        const u32 size_words = view_size_words(uav, slot);
        return size_words == 0 ? always : size_words;
    }
    if (slot >= (uav ? kGuardSizeUavSlots : kGuardSizeSrvSlots)) return always;
    const u32 index = m_builder.emit_constant_int(
        m_type_uint, (uav ? kGuardSizeSrvSlots : 0u) + slot);
    const u32 member = m_builder.emit_constant_int(m_type_uint, 2u);
    const u32 size_words = m_builder.emit_load(
        m_type_uint, m_builder.emit_access_chain(m_type_ptr_push_uint,
                                                 push_block_var(), {member, index}));
    return m_builder.emit_select(
        m_type_uint,
        m_builder.emit_integer_compare(SpvOp::OpIEqual, m_type_bool, size_words,
                                       m_const_u0),
        always, size_words);
}

u32 DxbcTranslator::guarded_span_function(u32 variable, u32 pointer_type,
                                          u32 count) {
    for (const GuardedSpanHelper& h : m_guarded_span_helpers) {
        if (h.variable == variable && h.pointer_type == pointer_type &&
            h.count == count) {
            return h.function;
        }
    }
    m_guarded_span_helpers.push_back(
        {variable, pointer_type, count, m_builder.allocate_id()});
    return m_guarded_span_helpers.back().function;
}

// The crossing case of load_guarded_word_span, out of line: inlined, every
// multi-word load carried a second copy of each load with a compare and two
// selects per word, though it runs only for a span crossing the end of its
// view. spirv_to_msl keeps these noinline.
bool DxbcTranslator::emit_guarded_span_helpers() {
    auto& b = m_builder;
    for (usize index = 0; index < m_guarded_span_helpers.size(); ++index) {
        const GuardedSpanHelper h = m_guarded_span_helpers[index];
        const u32 function_type =
            b.emit_type_function(m_type_uvec4, {m_type_uint, m_type_uint});
        // FunctionControl DontInline (2).
        b.emit_function_id(h.function, m_type_uvec4, function_type, 2u);
        b.emit_name(h.function, "vitreoGuardedSpan" + std::to_string(index));
        const u32 base_word = b.emit_function_parameter(m_type_uint);
        const u32 limit = b.emit_function_parameter(m_type_uint);
        (void)b.emit_label();
        u32 words[4]{m_const_u0, m_const_u0, m_const_u0, m_const_u0};
        for (u32 i = 0; i < h.count; ++i) {
            const u32 word =
                i == 0u ? base_word
                        : b.emit_iadd(m_type_uint, base_word,
                                      b.emit_constant_int(m_type_uint, i));
            u32 inside = b.emit_integer_compare(SpvOp::OpULessThan, m_type_bool, word, limit);
            if (i != 0u) {
                // Not where the address went past 2^32.
                inside = b.emit_logical(SpvOp::OpLogicalAnd, m_type_bool, inside,
                                        b.emit_integer_compare(SpvOp::OpUGreaterThan, m_type_bool,
                                                               word, base_word));
            }
            words[i] = guarded_buffer_word_load(h.variable, h.pointer_type, word, inside);
        }
        b.emit_return_value(b.emit_composite_construct(
            m_type_uvec4, {words[0], words[1], words[2], words[3]}));
        b.emit_function_end();
    }
    return true;
}

void DxbcTranslator::load_window_word_span(
    const ResourceRange& range, bool uav, u32 slot, u32 variable,
    u32 pointer_type, bool one_element, u32 base_word, u32 count,
    u32* out_words) {
    auto& b = m_builder;
    const u32 limit = buffer_word_limit(uav, slot);
    const u32 last =
        count == 1u ? base_word
                    : b.emit_iadd(m_type_uint, base_word,
                                  b.emit_constant_int(m_type_uint, count - 1u));
    const u32 last_inside =
        b.emit_integer_compare(SpvOp::OpULessThan, m_type_bool, last, limit);
    // An index near 2^32 (-1, say) wraps on the way to its last word.
    u32 literal = 0;
    const bool is_literal = b.uint_constant_value(base_word, literal);
    const bool wraps = count > 1u && !(is_literal && literal <= 0xFFFFFFFFu - (count - 1u));
    const u32 first_inside =
        wraps || (!one_element && count > 1u)
            ? b.emit_integer_compare(SpvOp::OpULessThan, m_type_bool, base_word, limit)
            : last_inside;
    const u32 inside = wraps ? b.emit_logical(SpvOp::OpLogicalAnd, m_type_bool,
                                              last_inside, first_inside)
                             : last_inside;
    // A null view has no address to load from: a read outside the view goes
    // to the slot after the heap's sentinel, which always holds zeros
    // (kDescriptorHeapWindowExtraSlots).
    const u32 element = m_view_size_index.at(slot);
    const u32 zeros = b.emit_iadd(m_type_uint, heap_window_limit(),
                                  b.emit_constant_int(m_type_uint, 1u));
    const u32 from = b.emit_select(m_type_uint, inside, element, zeros);
    // A literal address the buffer of zeros reaches needs no second choice.
    constexpr u32 kZeroWords = kDescriptorHeapWindowZeroBytes / 4u;
    const bool among_zeros = is_literal && literal < kZeroWords && count <= kZeroWords - literal;
    const u32 first =
        among_zeros ? base_word
                    : b.emit_select(m_type_uint, inside, base_word, m_const_u0);
    const bool nonuniform = m_nonuniform_slots.contains(element);
    if (nonuniform) b.emit_decorate(from, SpvDecoration::NonUniform);
    for (u32 i = 0; i < count; ++i) {
        const u32 word =
            i == 0u ? first
                    : b.emit_iadd(m_type_uint, first, b.emit_constant_int(m_type_uint, i));
        const u32 pointer =
            b.emit_access_chain(pointer_type, range.variable, {from, m_const_u0, word});
        if (nonuniform) b.emit_decorate(pointer, SpvDecoration::NonUniform);
        out_words[i] = b.emit_load(m_type_uint, pointer);
        // Loaded here, not where the choice below uses it: inside a branch
        // the Metal compiler does not move the load out of the shader body.
        if (!one_element && count > 1u) b.emit_name(out_words[i], "vitreo_window_word");
    }
    if (one_element || count == 1u) return;

    // A read across the end of its view: the words before the end are
    // still read, each on its own.
    const u32 crossing = b.emit_logical(
        SpvOp::OpLogicalAnd, m_type_bool,
        b.emit_integer_compare(SpvOp::OpUGreaterThanEqual, m_type_bool, last, limit),
        first_inside);
    const u32 before = b.allocate_id();
    const u32 crossing_block = b.allocate_id();
    const u32 merge_block = b.allocate_id();
    b.emit_branch(before);
    b.emit_label_id(before);
    b.emit_selection_merge(merge_block);
    b.emit_branch_conditional(crossing, crossing_block, merge_block);
    b.emit_label_id(crossing_block);
    u32 kept[4]{};
    for (u32 i = 0; i + 1u < count; ++i) {
        const u32 word =
            i == 0u ? base_word
                    : b.emit_iadd(m_type_uint, base_word, b.emit_constant_int(m_type_uint, i));
        kept[i] = guarded_buffer_word_load(
            variable, pointer_type, word,
            b.emit_integer_compare(SpvOp::OpULessThan, m_type_bool, word, limit));
    }
    b.emit_branch(merge_block);
    b.emit_label_id(merge_block);
    for (u32 i = 0; i + 1u < count; ++i) {
        out_words[i] =
            b.emit_phi(m_type_uint, {{out_words[i], before}, {kept[i], crossing_block}});
    }
}

void DxbcTranslator::load_guarded_word_span(
    bool uav, u32 slot, u32 variable, u32 pointer_type,
    bool indexed_through_member, bool one_element, u32 base_word, u32 count,
    u32* out_words) {
    if (count == 0u || out_words == nullptr) return;
    if (count > 4u) count = 4u;
    const ResourceRange* const range = find_range(
        uav ? DxbcRegisterClass::UnorderedAccess : DxbcRegisterClass::ShaderResource, slot);
    if (range != nullptr && is_heap_window(*range) && heap_window_key(uav, slot) &&
        m_view_size_index.contains(slot)) {
        load_window_word_span(*range, uav, slot, variable, pointer_type, one_element,
                              base_word, count, out_words);
        return;
    }
    if (count == 1u) {
        out_words[0] = guarded_buffer_word_load(
            variable, pointer_type, base_word,
            buffer_word_in_bounds(uav, slot, base_word));
        return;
    }
    // Last word in bounds implies every earlier word is, unless the address
    // wraps on the way there (an index near 2^32: -1, say). The plain loads
    // then have affine addresses (base, base+1, ...), which is what the
    // Metal compiler widens into one vector load. The per-word select
    // clamps each address to 0 and blocks that.
    const u32 last = m_builder.emit_iadd(
        m_type_uint, base_word,
        m_builder.emit_constant_int(m_type_uint, count - 1u));
    u32 span_in = buffer_word_in_bounds(uav, slot, last);
    if (u32 literal = 0; !m_builder.uint_constant_value(base_word, literal) ||
                         literal > 0xFFFFFFFFu - (count - 1u)) {
        span_in = m_builder.emit_logical(
            SpvOp::OpLogicalAnd, m_type_bool, span_in,
            m_builder.emit_integer_compare(SpvOp::OpULessThan, m_type_bool, base_word, last));
    }
    const u32 read_block = m_builder.allocate_id();
    const u32 slow_block = m_builder.allocate_id();
    const u32 merge_block = m_builder.allocate_id();
    m_builder.emit_selection_merge(merge_block);
    m_builder.emit_branch_conditional(span_in, read_block, slow_block);

    const auto word_at = [&](u32 i) {
        return i == 0u ? base_word
                       : m_builder.emit_iadd(
                             m_type_uint, base_word,
                             m_builder.emit_constant_int(m_type_uint, i));
    };
    const auto plain_load = [&](u32 word) {
        const u32 member = m_builder.emit_constant_int(m_type_uint, 0u);
        const u32 pointer = indexed_through_member
            ? m_builder.emit_access_chain(pointer_type, variable,
                                          {member, word})
            : m_builder.emit_access_chain(pointer_type, variable, {word});
        return m_builder.emit_load(m_type_uint, pointer);
    };

    m_builder.emit_label_id(read_block);
    u32 fast[4]{};
    for (u32 i = 0; i < count; ++i) fast[i] = plain_load(word_at(i));
    m_builder.emit_branch(merge_block);

    // The crossing case: each word checked against the view on its own.
    // For a module-scope buffer that is a call (emit_guarded_span_helpers);
    // a descriptor-array element is an access chain local to this
    // function, which another function cannot name, so it stays inline.
    m_builder.emit_label_id(slow_block);
    u32 slow[4]{};
    if (m_builder.is_global_variable(variable)) {
        const u32 crossing = m_builder.emit_function_call(
            m_type_uvec4, guarded_span_function(variable, pointer_type, count),
            {base_word, buffer_word_limit(uav, slot)});
        for (u32 i = 0; i < count; ++i) {
            slow[i] = m_builder.emit_composite_extract(m_type_uint, crossing, {i});
        }
    } else {
        for (u32 i = 0; i < count; ++i) {
            const u32 word = word_at(i);
            u32 inside = buffer_word_in_bounds(uav, slot, word);
            if (i != 0u) {
                inside = m_builder.emit_logical(
                    SpvOp::OpLogicalAnd, m_type_bool, inside,
                    m_builder.emit_integer_compare(SpvOp::OpUGreaterThan, m_type_bool, word, base_word));
            }
            slow[i] = guarded_buffer_word_load(variable, pointer_type, word, inside);
        }
    }
    m_builder.emit_branch(merge_block);

    m_builder.emit_label_id(merge_block);
    for (u32 i = 0; i < count; ++i) {
        out_words[i] = m_builder.emit_phi(
            m_type_uint, {{fast[i], read_block}, {slow[i], slow_block}});
    }
}

u32 DxbcTranslator::guarded_buffer_word_load(u32 variable, u32 pointer_type,
                                             u32 word, u32 in_bounds) {
    const u32 safe_word =
        m_builder.emit_select(m_type_uint, in_bounds, word, m_const_u0);
    const u32 member = m_builder.emit_constant_int(m_type_uint, 0u);
    const u32 pointer = m_builder.emit_access_chain(pointer_type, variable,
                                                    {member, safe_word});
    const u32 loaded = m_builder.emit_load(m_type_uint, pointer);
    return m_builder.emit_select(m_type_uint, in_bounds, loaded, m_const_u0);
}

void DxbcTranslator::guarded_buffer_word_store(u32 variable, u32 pointer_type,
                                               u32 word, u32 value,
                                               u32 in_bounds) {
    const u32 write_block = m_builder.allocate_id();
    const u32 merge_block = m_builder.allocate_id();
    m_builder.emit_selection_merge(merge_block);
    m_builder.emit_branch_conditional(in_bounds, write_block, merge_block);
    m_builder.emit_label_id(write_block);
    const u32 member = m_builder.emit_constant_int(m_type_uint, 0u);
    m_builder.emit_store(
        m_builder.emit_access_chain(pointer_type, variable, {member, word}),
        value);
    m_builder.emit_branch(merge_block);
    m_builder.emit_label_id(merge_block);
}

bool DxbcTranslator::structured_word(const Sm4Operand& element,
                                     const Sm4Operand& offset, u32 stride,
                                     u32& word) {
    // Learn ld_structured: element * stride + byteOffset, both multiples of 4.
    // Counted in words the literal parts stay literals the Metal compiler adds
    // to an address, and an element past 4 GiB does not wrap back into its view.
    auto& b = m_builder;
    const auto uint_operand = [&](const Sm4Operand& operand, u32& value) {
        u32 literal = 0;
        if (immediate_uint(operand, literal)) {
            value = b.emit_constant_int(m_type_uint, literal);
            return true;
        }
        u32 bits = 0;
        if (!load_vec4(operand, bits)) return false;
        value = b.emit_composite_extract(m_type_uint,
                                         b.emit_bitcast(m_type_uvec4, bits), {0u});
        return true;
    };
    u32 index = 0, bytes = 0;
    if (!uint_operand(element, index) || !uint_operand(offset, bytes)) return false;
    if (stride != 4u) {
        index = b.emit_imul(m_type_uint, index, b.emit_constant_int(m_type_uint, stride / 4u));
    }
    const u32 field =
        b.emit_shift_right_logical(m_type_uint, bytes, b.emit_constant_int(m_type_uint, 2u));
    word = field == m_const_u0 ? index : b.emit_iadd(m_type_uint, index, field);
    return true;
}

bool DxbcTranslator::resolve_structured_operand(
    const Sm4Operand& resource, const char* opcode_name,
    u32& variable, u32& stride, u32& word_pointer_type,
    bool& indexed_through_member) {
    const std::string prefix = std::string(opcode_name) + ": ";
    if (resource.type == Sm4OperandType::Resource) {
        const auto found = m_structured_srv_vars.find(resource.index0);
        if (found == m_structured_srv_vars.end()) {
            return fail(prefix + "undeclared structured t" +
                        std::to_string(resource.index0));
        }
        variable = found->second;
        stride = m_structured_srv_strides[resource.index0];
        word_pointer_type = m_type_ptr_storage_buffer_uint;
        indexed_through_member = true;
    } else if (resource.type == Sm4OperandType::UnorderedAccessView) {
        const auto found = m_structured_uav_vars.find(resource.index0);
        if (found == m_structured_uav_vars.end()) {
            return fail(prefix + "undeclared structured u" +
                        std::to_string(resource.index0));
        }
        variable = found->second;
        stride = m_structured_uav_strides[resource.index0];
        word_pointer_type = m_type_ptr_storage_buffer_uint;
        indexed_through_member = true;
    } else if (resource.type == Sm4OperandType::ThreadGroupSharedMemory) {
        if (m_result.stage != ShaderStage::Compute) {
            return fail(prefix + "groupshared memory outside compute");
        }
        const auto found = m_tgsm_vars.find(resource.index0);
        const auto stride_it = m_tgsm_strides.find(resource.index0);
        if (found == m_tgsm_vars.end() || stride_it == m_tgsm_strides.end()) {
            return fail(prefix + "undeclared structured g" +
                        std::to_string(resource.index0));
        }
        variable = found->second;
        stride = stride_it->second;
        word_pointer_type = m_type_ptr_workgroup_uint;
        indexed_through_member = false;
    } else {
        return fail(prefix + "resource is not a t#, u# or g# operand");
    }
    if (stride == 0u || (stride % 4u) != 0u) {
        return fail(prefix + "structure stride " + std::to_string(stride) +
                    " is not a word multiple");
    }
    return true;
}

} // namespace vitreo::graphics::dxbc_spirv_detail
