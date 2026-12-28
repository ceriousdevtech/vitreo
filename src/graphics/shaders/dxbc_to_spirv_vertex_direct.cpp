// SPDX-License-Identifier: LGPL-2.1-only

/// @file dxbc_to_spirv_vertex_direct.cpp
/// @brief Vertex fetches through the draw's record
/// (DxbcTranslationOptions::vertex_direct, VERTEX_RECORD_*).
///
/// Learn (D3D12_BUFFER_SRV, D3D12_VERTEX_BUFFER_VIEW): a typed buffer view may
/// have any format or none, and an input slot any byte address and stride. A
/// shader that asks for each fetch which one it has carries the code of every
/// answer, and its loads stand behind branches, where the Metal compiler
/// leaves them in the program it runs for each vertex. The CPU knows the
/// answers when it records the draw. It writes them into one small record, and
/// each fetch is one read with one bounds test.
///
/// The record is constant memory of a known size, so the Metal compiler may
/// read it once for the draw, also for a fetch behind a branch. The words of a
/// typed view are not: they are read where they are used.

#include "graphics/shaders/dxbc_to_spirv_internal.hpp"

#include <algorithm>

namespace vitreo::graphics::dxbc_spirv_detail {

u32 DxbcTranslator::vertex_record_word(u32 word) {
    auto& b = m_builder;
    if (m_vertex_record_var == 0) {
        m_vertex_record_length = b.emit_open_constant(m_type_uint);
        const u32 words = b.emit_type_array(m_type_uvec4, m_vertex_record_length.id);
        b.emit_decorate(words, SpvDecoration::ArrayStride, 16u);
        const u32 block = b.emit_type_struct({words});
        b.emit_decorate(block, SpvDecoration::Block);
        b.emit_member_decorate(block, 0, SpvDecoration::Offset, 0);
        m_vertex_record_var = b.emit_variable(
            b.emit_type_pointer(SpvStorageClass::Uniform, block), SpvStorageClass::Uniform);
        b.emit_name(m_vertex_record_var, "vitreo_vertex_record");
        b.emit_decorate(m_vertex_record_var, SpvDecoration::DescriptorSet, 4);
        b.emit_decorate(m_vertex_record_var, SpvDecoration::Binding, VERTEX_RECORD_BINDING);
        m_type_ptr_uniform_uint = b.emit_type_pointer(SpvStorageClass::Uniform, m_type_uint);
        m_entry_interface.push_back(m_vertex_record_var);
    }
    const u32 value = b.emit_load(
        m_type_uint,
        b.emit_access_chain(m_type_ptr_uniform_uint, m_vertex_record_var,
                            {m_const_u0, b.emit_constant_int(m_type_uint, word / 4u),
                             b.emit_constant_int(m_type_uint, word % 4u)}));
    b.emit_name(value, "vitreo_view_limit_snapshot");
    return value;
}

void DxbcTranslator::finalize_vertex_record() {
    if (m_vertex_record_var == 0) return;
    const usize words = m_result.vertex_direct_streams.size() * VERTEX_RECORD_STREAM_WORDS +
                        m_result.vertex_direct_views.size();
    m_builder.set_open_constant(m_vertex_record_length, static_cast<u32>((words + 3u) / 4u));
}

std::array<u32, 4> DxbcTranslator::vertex_direct_dwords(const VertexPullElement& element,
                                                        u32 bytes, u32 skip, u32 index) {
    auto& b = m_builder;
    const u32 entry = static_cast<u32>(m_result.vertex_direct_streams.size());
    bytes += skip;
    m_result.vertex_direct_streams.push_back({element.slot, element.offset - skip, bytes});
    const u32 at = entry * VERTEX_RECORD_STREAM_WORDS;
    const u32 inside = b.emit_integer_compare(SpvOp::OpULessThanEqual, m_type_bool, index,
                                              vertex_record_word(at + 3u));
    // One read of all its dwords: the Metal compiler does not join reads of
    // one each.
    const u32 dwords = (bytes + 3u) / 4u;
    const u32 type = dwords == 1u   ? m_type_uint
                     : dwords == 2u ? m_type_uvec2
                     : dwords == 3u ? m_type_uvec3
                                    : m_type_uvec4;
    const u32 read_block = b.allocate_id();
    const u32 outside_block = b.allocate_id();
    const u32 merge = b.allocate_id();
    b.emit_selection_merge(merge);
    b.emit_branch_conditional(inside, read_block, outside_block);
    b.emit_label_id(read_block);
    const u32 address = b.emit_composite_construct(
        m_type_uvec2, {vertex_record_word(at), vertex_record_word(at + 1u)});
    const u32 base = b.emit_bitcast(m_type_ptr_physical_uint, address);
    const u32 dword = b.emit_imul(m_type_uint, index, vertex_record_word(at + 2u));
    u32 pointer = b.allocate_id();
    b.set_section(SpirvBuilder::Section::Functions);
    b.emit(SpvOp::OpPtrAccessChain, {m_type_ptr_physical_uint, pointer, base, dword});
    if (dwords > 1u) {
        u32& pointer_type = m_type_ptr_physical_uints[dwords - 2u];
        if (pointer_type == 0) {
            pointer_type = b.emit_type_pointer(SpvStorageClass::PhysicalStorageBuffer, type);
        }
        pointer = b.emit_bitcast(pointer_type, pointer);
    }
    const u32 value = b.emit_load_aligned(type, pointer, 4u);
    b.emit_branch(merge);
    b.emit_label_id(outside_block);
    b.emit_branch(merge);
    b.emit_label_id(merge);
    const u32 zero = dwords == 1u
        ? m_const_u0
        : b.emit_constant_composite(type, std::vector<u32>(dwords, m_const_u0));
    const u32 joined = b.emit_phi(type, {{value, read_block}, {zero, outside_block}});
    std::array<u32, 4> read{joined};
    for (u32 i = 0; dwords > 1u && i < dwords; ++i) {
        read[i] = b.emit_composite_extract(m_type_uint, joined, {i});
    }
    return read;
}

void DxbcTranslator::begin_vertex_record() {
    if (!m_options.vertex_direct || m_result.stage != ShaderStage::Vertex) return;
    m_vertex_record_begin = m_builder.function_word_count();
    // This block comes before all others of the entry function, also those
    // behind a loop's header.
    m_vertex_record_mark = m_builder.dominance_mark();
    m_vertex_record_mark.levels.clear();
}

const DxbcTranslator::DirectView* DxbcTranslator::vertex_direct_view(u32 range_id, u32 return_type) {
    auto& b = m_builder;
    if (!m_options.vertex_direct || m_result.stage != ShaderStage::Vertex ||
        !b.dominates_here(m_vertex_record_mark)) {
        return nullptr;
    }
    const ResourceRange* range = find_range(DxbcRegisterClass::ShaderResource, range_id);
    if (range == nullptr || !is_heap_window(*range)) return nullptr;
    // The literal element this instruction's heap slot was looked up for.
    const u32 heap_slot = descriptor_slot_index(false, range_id);
    std::optional<u32> element;
    for (const auto& [key, slots] : m_heap_window_slots) {
        u32 literal = 0;
        if (key.first != range->variable || !b.uint_constant_value(key.second, literal)) continue;
        if (std::any_of(slots.begin(), slots.end(),
                        [&](const DominatingValue& slot) { return slot.value == heap_slot; })) {
            element = literal;
            break;
        }
    }
    if (!element) return nullptr;
    // One segment holds it; were there two, the draw's tables would choose.
    const DxbcTranslationOptions::DescriptorHeapWindow::Segment* holds = nullptr;
    for (const auto& array : m_options.heap_window.arrays) {
        if (array.register_class != DxbcRegisterClass::ShaderResource ||
            array.space != range->resolved.declaration.space ||
            array.first_register != range->resolved.declaration.lower) {
            continue;
        }
        for (const auto& segment : array.segments) {
            if (*element - segment.first_element >= segment.count) continue;
            if (holds != nullptr) return nullptr;
            holds = &segment;
        }
        break;
    }
    if (holds == nullptr) return nullptr;
    const VertexDirectView view{holds->base_word, *element - holds->first_element,
                                return_type == 4u   ? kTypedBufferTextureUint
                                : return_type == 3u ? kTypedBufferTextureSint
                                                    : kTypedBufferTextureFloat};
    auto& views = m_result.vertex_direct_views;
    const auto known = std::find(views.begin(), views.end(), view);
    const usize at = static_cast<usize>(known - views.begin());
    if (known == views.end()) {
        views.push_back(view);
        m_vertex_direct_views.emplace_back();
    }
    auto& loaded = m_vertex_direct_views[at];
    for (const DirectView& earlier : loaded) {
        if (b.dominates_here(earlier.mark)) return &earlier;
    }
    const usize from = b.function_word_count();
    if (m_vertex_typed_views_var == 0) {
        m_vertex_typed_views_var = declare_expansion_buffer(
            m_type_uvec2, kTypedViewWords * 4u, "vitreo_typed_views", VERTEX_RECORD_VIEWS_BINDING,
            /*read_only=*/true);
        m_type_ptr_storage_buffer_uvec2 =
            b.emit_type_pointer(SpvStorageClass::StorageBuffer, m_type_uvec2);
        m_entry_interface.push_back(m_vertex_typed_views_var);
    }
    DirectView made;
    made.index = vertex_record_word(
        static_cast<u32>(m_result.vertex_direct_streams.size()) * VERTEX_RECORD_STREAM_WORDS +
        static_cast<u32>(at));
    const u32 words = b.emit_load(
        m_type_uvec2, b.emit_access_chain(m_type_ptr_storage_buffer_uvec2,
                                          m_vertex_typed_views_var, {m_const_u0, made.index}));
    b.emit_name(words, "vitreo_view_limit_snapshot");
    made.count = b.emit_composite_extract(m_type_uint, words, {0u});
    made.entry = b.emit_composite_extract(m_type_uint, words, {1u});
    made.mark = b.dominance_mark();
    if (!m_loop_stack.empty()) {
        // Once, not in each iteration.
        const usize words_made = b.function_word_count() - from;
        b.move_function_words(from, m_vertex_record_begin);
        m_vertex_record_begin += words_made;
        made.mark = m_vertex_record_mark;
    }
    loaded.push_back(std::move(made));
    return &loaded.back();
}

u32 DxbcTranslator::vertex_direct_load(u32 range_id, u32 element, u32 return_type,
                                       u32 result_type, u32 image_type) {
    auto& b = m_builder;
    const DirectView* view = vertex_direct_view(range_id, return_type);
    if (view == nullptr) return 0;
    const ResourceRange* range = find_range(DxbcRegisterClass::ShaderResource, range_id);
    const u32 in_view =
        b.emit_integer_compare(SpvOp::OpULessThan, m_type_bool, element, view->count);
    // Learn (ld; D3D11.3 22.4.6): past the view, 0 and the default alpha.
    // Element 0 is read there and dropped, without a branch; a view without
    // elements has no texture, which reads as 0.
    const u32 read = b.emit_image_fetch_plain(
        result_type,
        b.emit_load(image_type, b.emit_access_chain(range->element_pointer_type, range->variable,
                                                    {view->index})),
        b.emit_iadd(m_type_uint, b.emit_select(m_type_uint, in_view, element, m_const_u0),
                    typed_buffer_bias(view->entry)));
    const u32 outside = typed_buffer_out_of_view(result_type, return_type, view->entry);
    return b.emit_select(
        result_type, b.emit_composite_construct(m_type_bvec4, {in_view, in_view, in_view, in_view}),
        read, outside);
}

}  // namespace vitreo::graphics::dxbc_spirv_detail
