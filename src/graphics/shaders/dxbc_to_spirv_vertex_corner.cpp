// SPDX-License-Identifier: LGPL-2.1-only

/// @file dxbc_to_spirv_vertex_corner.cpp
/// @brief SV_CullDistance culled inside one vertex draw.
///
/// D3D11.3 15.4.2: a primitive is discarded when, for one cull distance,
/// the value is negative (or NaN) at every one of its vertices. Metal has no
/// cull distances, and a vertex function sees only its own vertex. With
/// DxbcTranslationOptions::vertex_cull_corner_vertices the draw is issued
/// NON-indexed over the list's n * primitives vertices. Every vertex runs
/// the translated program for its own corner, fetching the corner's index
/// from the index buffer and its inputs through the vertex-pull table. A
/// primitive is culled only when one cull distance is out at every corner,
/// so a vertex whose own corner has none out keeps its primitive and is
/// done; otherwise it runs a cull-only copy of the program for each other
/// corner, and the corners' cull distances decide the primitive (every
/// vertex of the primitive computes the same verdict from the same values,
/// unless its own corner shows the primitive is kept, which every corner
/// then agrees on: the verdict needs all corners out). A culled primitive
/// has every vertex moved outside the clip volume, as the capture path's
/// pass C does (gs_passthrough.hpp).
///
/// Index fetch (Learn, D3D12_INDEX_BUFFER_VIEW; D3D11.3 8.3.1): index
/// StartIndexLocation + i of the view, 16 or 32 bits little-endian; an index
/// read past SizeInBytes is 0. The vertex the corner fetches is that index
/// plus BaseVertexLocation; SV_VertexID is the index itself (VertexIndex -
/// BaseVertex, as dxbc_to_spirv_signature.cpp defines it). Non-indexed:
/// vertex StartVertexLocation + i, SV_VertexID i.

#include "graphics/shaders/dxbc_to_spirv_internal.hpp"

#include <algorithm>
#include <unordered_set>

namespace vitreo::graphics::dxbc_spirv_detail {

u32 DxbcTranslator::corner_private_builtin(SpvBuiltIn builtin) {
    u32& var = builtin == SpvBuiltIn::VertexIndex     ? m_corner_vertex_var
               : builtin == SpvBuiltIn::InstanceIndex ? m_corner_instance_var
                                                      : m_corner_base_vertex_var;
    if (var == 0) {
        const u32 ptr = m_builder.emit_type_pointer(SpvStorageClass::Private,
                                                    m_type_uint);
        var = m_builder.emit_variable(ptr, SpvStorageClass::Private);
        m_builder.emit_name(var, builtin == SpvBuiltIn::VertexIndex
                                     ? "vitreo_corner_vertex_index"
                                 : builtin == SpvBuiltIn::InstanceIndex
                                     ? "vitreo_corner_instance_index"
                                     : "vitreo_corner_base_vertex");
    }
    return var;
}

u32 DxbcTranslator::vertex_cull_distance_out(u32 bits) {
    auto& b = m_builder;
    const auto cu = [&](u32 value) { return b.emit_constant_int(m_type_uint, value); };
    // D3D11.3 15.4.2 on the bits: below 0 or NaN is out, -0.0 is in.
    const u32 magnitude = b.emit_bitwise_and(m_type_uint, bits, cu(0x7FFFFFFFu));
    const u32 nan = b.emit_integer_compare(SpvOp::OpUGreaterThan, m_type_bool,
                                            magnitude, cu(0x7F800000u));
    const u32 negative = b.emit_logical(
        SpvOp::OpLogicalAnd, m_type_bool,
        b.emit_inotequal(m_type_bool, b.emit_bitwise_and(m_type_uint, bits, cu(0x80000000u)),
                         m_const_u0),
        b.emit_inotequal(m_type_bool, bits, cu(0x80000000u)));
    return b.emit_logical(SpvOp::OpLogicalOr, m_type_bool, nan, negative);
}

u32 DxbcTranslator::culled_vertex_position() {
    auto& b = m_builder;
    return b.emit_constant_composite(
        m_type_vec4,
        {b.emit_constant_float(m_type_float, 2.0f),
         b.emit_constant_float(m_type_float, 2.0f),
         b.emit_constant_float(m_type_float, 2.0f),
         b.emit_constant_float(m_type_float, 1.0f)});
}

void DxbcTranslator::emit_culled_vertex_position(u32 culled) {
    auto& b = m_builder;
    const u32 outside = culled_vertex_position();
    const u32 position = b.emit_load(m_type_vec4, m_position_output);
    b.emit_store(m_position_output, b.emit_select(m_type_vec4, culled, outside, position));
}

bool DxbcTranslator::emit_vertex_instance_cull_epilogue() {
    if (m_position_output == 0) return fail("instance cull: no SV_Position");
    auto& b = m_builder;
    u32 culled = 0;
    for (const auto& output : m_container.output_signature) {
        if (output.system_value_type != 3u) continue;  // D3D_NAME_CULL_DISTANCE
        const auto var = m_output_vars.find(output.register_num);
        const auto type = m_output_value_types.find(output.register_num);
        if (var == m_output_vars.end() || type == m_output_value_types.end()) {
            return fail("instance cull: cull distance has no variable");
        }
        const u32 value = b.emit_load(type->second, var->second);
        const u32 bits = type->second == m_type_uvec4 ? value : b.emit_bitcast(m_type_uvec4, value);
        for (u32 lane = 0; lane < 4; ++lane) {
            if ((output.component_mask & (1u << lane)) == 0) continue;
            const u32 out = vertex_cull_distance_out(
                b.emit_composite_extract(m_type_uint, bits, {lane}));
            culled = culled == 0 ? out : b.emit_logical(SpvOp::OpLogicalOr, m_type_bool, culled, out);
        }
    }
    if (culled == 0) return fail("instance cull: no cull distance lanes");
    emit_culled_vertex_position(culled);
    return true;
}

bool DxbcTranslator::emit_vertex_corner_main(u32 body) {
    auto& b = m_builder;
    const u32 n = m_options.vertex_cull_corner_vertices;
    if (n == 0 || n > 3) {
        return fail("per-corner culling: a primitive has 1, 2 or 3 vertices");
    }
    const bool index_pass = m_options.vertex_cull_index_pass;
    const bool decode_draw = m_options.vertex_cull_decode_draw;
    const bool instance_prepass = m_options.vertex_cull_instance_prepass;
    const bool instance_args = m_options.vertex_cull_instance_args;
    const bool instance_flags = m_options.vertex_cull_instance_flags;
    const bool instance_split = instance_prepass || instance_flags;
    if ((index_pass || decode_draw) && n != 3) {
        return fail("cull index pass: triangle lists only");
    }
    if (!m_options.vertex_pulling) {
        return fail("per-corner culling needs vertex pulling");
    }
    if (!m_uav_vars.empty()) {
        return fail("per-corner culling: the vertex shader writes UAVs, "
                    "which would run once per corner");
    }
    if (m_position_output == 0) {
        return fail("per-corner culling: the vertex shader writes no "
                    "SV_Position");
    }
    struct Cull {
        u32 var;
        u32 type;
        u32 component;
    };
    std::vector<Cull> culls;
    for (const auto& output : m_container.output_signature) {
        if (output.system_value_type != 3u) continue;  // D3D_NAME_CULL_DISTANCE
        const auto var = m_output_vars.find(output.register_num);
        const auto type = m_output_value_types.find(output.register_num);
        if (var == m_output_vars.end() || type == m_output_value_types.end()) {
            return fail("per-corner culling: cull distance o" +
                        std::to_string(output.register_num) +
                        " has no variable");
        }
        for (u32 c = 0; c < 4; ++c) {
            if ((output.component_mask & (1u << c)) != 0u) {
                culls.push_back({var->second, type->second, c});
            }
        }
    }
    if (culls.empty()) {
        return fail("per-corner culling: the vertex shader writes no "
                    "SV_CullDistance");
    }

    const bool pure_cull = !b.has_capability(SpvCapability::GroupNonUniform) &&
        !b.has_capability(SpvCapability::RayQueryKHR) &&
        m_raw_uav_vars.empty() && m_structured_uav_vars.empty() && m_uav_counter_vars.empty() &&
        std::none_of(m_ranges.begin(), m_ranges.end(), [](const auto& range) {
            return range.first.first == DxbcRegisterClass::UnorderedAccess;
        });
    if ((instance_args && !instance_prepass) ||
        (instance_split && (n != 3 || index_pass || decode_draw ||
            (instance_prepass && instance_flags) || m_options.vertex_cull_pad_peers ||
            !pure_cull || m_clip_distance_output != 0 || m_layer_output != 0 ||
            m_viewport_output != 0))) {
        return fail("instance cull prepass: unsupported vertex shader or entry mode");
    }
    const bool compatible_peers = m_options.vertex_cull_share_peers && n == 3 &&
        !index_pass && !decode_draw && !instance_split && culls.size() <= 32 && pure_cull;
    const bool pad_peers = m_options.vertex_cull_pad_peers && compatible_peers &&
        m_clip_distance_output == 0 && m_layer_output == 0 && m_viewport_output == 0;
    const bool share_peers = compatible_peers && (!m_options.vertex_cull_pad_peers || pad_peers);

    if (n == 3 && !index_pass && !decode_draw &&
        (m_options.vertex_cull_prove_instance || instance_split)) {
        u32 instance_inputs = 0;
        for (const auto& pulled : m_pulled_vertex_inputs) {
            if (pulled.reg >= 32u || pulled.reg >= m_options.vertex_pull.size() ||
                m_input_scalar_builtins.contains(pulled.reg)) continue;
            const auto& element = m_options.vertex_pull[pulled.reg];
            if (element.kind != VertexPullKind::None && element.per_instance) {
                instance_inputs |= 1u << pulled.reg;
            }
        }
        for (const auto& [reg, builtins] : m_input_scalar_builtins) {
            if (reg < 32u && !m_input_vars.contains(reg) && builtins.size() == 1 &&
                builtins.front().var == m_corner_instance_var) {
                instance_inputs |= 1u << reg;
            }
        }
        m_result.vertex_cull_instance_invariant =
            vertex_cull_distances_constant_per_instance(m_container, instance_inputs);
    }
    if (instance_split && !m_result.vertex_cull_instance_invariant) {
        return fail("instance cull prepass: cull distances vary within an instance");
    }

    // Every corner in an instance has the same cull result. Keep the
    // normal robust corner fetch and its primitive order, and run just the
    // vertex's own shader. Padded variants still use their peer layout.
    const bool own_only = m_result.vertex_cull_instance_invariant && !pad_peers;

    const auto add_interface = [&](u32 var) {
        if (std::find(m_entry_interface.begin(), m_entry_interface.end(),
                      var) == m_entry_interface.end()) {
            m_entry_interface.push_back(var);
        }
    };
    if (m_vertex_pull_table == 0) {
        m_vertex_pull_table = declare_expansion_buffer(
            m_type_uint, 4u, "vitreo_vertex_pull", VERTEX_PULL_TABLE_BINDING,
            /*read_only=*/true);
    }
    add_interface(m_vertex_pull_table);
    vertex_pull_ensure_types();
    const u32 vertex_var = corner_private_builtin(SpvBuiltIn::VertexIndex);
    const u32 base_var = corner_private_builtin(SpvBuiltIn::BaseVertex);
    add_interface(vertex_var);
    add_interface(base_var);
    const u32 draw_vertex = b.emit_variable(m_type_ptr_input_uint,
                                            SpvStorageClass::Input);
    b.emit_name(draw_vertex, "vitreo_corner_draw_vertex");
    b.emit_decorate(draw_vertex, SpvDecoration::BuiltIn,
                    static_cast<u32>(SpvBuiltIn::VertexIndex));
    add_interface(draw_vertex);

    u32 cull_body = 0;
    u32 culled_var = 0;
    if (!own_only || instance_prepass) {
        // The other corners need only their cull distances: a copy of the
        // program that stores nothing else, so Metal's compiler drops the work
        // (fetches, samples, math) that fed the other outputs.
        std::unordered_set<u32> unused_outputs;
        for (const auto& [reg, var] : m_output_vars) {
            if (std::none_of(culls.begin(), culls.end(),
                             [&](const Cull& c) { return c.var == var; })) {
                unused_outputs.insert(var);
            }
        }
        if (std::none_of(culls.begin(), culls.end(),
                         [&](const Cull& c) { return c.var == m_position_output; })) {
            unused_outputs.insert(m_position_output);
        }
        // The copies run after this vertex's own corner, whose system-value
        // outputs are retained.
        for (const u32 builtin : {m_clip_distance_output, m_layer_output, m_viewport_output}) {
            if (builtin != 0) unused_outputs.insert(builtin);
        }
        cull_body = b.clone_function(body, unused_outputs);
        if (cull_body == 0) return fail("per-corner culling: the program could not be copied");
        b.emit_name(cull_body, "vitreo_vs_cull_body");
    }
    if (!own_only) {
        culled_var = b.emit_variable(
            b.emit_type_pointer(SpvStorageClass::Private, m_type_uint), SpvStorageClass::Private);
        b.emit_name(culled_var, "vitreo_corner_culled");
        add_interface(culled_var);
    }
    // The index pass's output: three 32-bit indexes per triangle, written
    // to the capture binding (set 4, binding 0).
    // The draw's own instance and base instance: the per-corner and index
    // pass draws run the list's instances, the decode draw one instance,
    // whose indexes name the list's instance.
    u32 real_instance_var = 0;
    if (const auto found = m_builtin_inputs.find(static_cast<u32>(SpvBuiltIn::InstanceIndex));
        found != m_builtin_inputs.end()) {
        real_instance_var = found->second;
    } else {
        real_instance_var = b.emit_variable(m_type_ptr_input_uint, SpvStorageClass::Input);
        b.emit_name(real_instance_var, "vitreo_corner_draw_instance");
        b.emit_decorate(real_instance_var, SpvDecoration::BuiltIn,
                        static_cast<u32>(SpvBuiltIn::InstanceIndex));
        m_builtin_inputs[static_cast<u32>(SpvBuiltIn::InstanceIndex)] = real_instance_var;
    }
    add_interface(real_instance_var);
    b.emit_capability(SpvCapability::DrawParameters);
    b.emit_extension("SPV_KHR_shader_draw_parameters");
    const u32 base_instance_var = builtin_input(SpvBuiltIn::BaseInstance, "vitreo_base_instance");
    add_interface(base_instance_var);
    u32 index_out = 0;
    if (index_pass) {
        index_out = declare_expansion_buffer(m_type_uint, 4u, "vitreo_cull_indices",
                                             0u, /*read_only=*/false);
        add_interface(index_out);
    }
    u32 flags_buffer = 0;
    if (instance_split) {
        flags_buffer = declare_expansion_buffer(m_type_uint, 4u, "vitreo_cull_instance_flags",
                                                0u, /*read_only=*/instance_flags);
        add_interface(flags_buffer);
    }

    m_main_func = b.emit_function(m_type_void, m_func_type);
    b.emit_name(m_main_func, "main");
    (void)b.emit_label();
    const auto cu = [&](u32 v) { return b.emit_constant_int(m_type_uint, v); };
    const auto table_word = [&](u32 entry, u32 word) {
        return b.emit_load(
            m_type_uint,
            b.emit_access_chain(
                m_type_ptr_storage_buffer_uint, m_vertex_pull_table,
                {m_const_u0, cu(entry * VERTEX_PULL_TABLE_ENTRY_WORDS + word)}));
    };
    const u32 ib_lo = table_word(VERTEX_PULL_TABLE_INDEX_BUFFER, 0);
    const u32 ib_hi = table_word(VERTEX_PULL_TABLE_INDEX_BUFFER, 1);
    const u32 ib_size = table_word(VERTEX_PULL_TABLE_INDEX_BUFFER, 2);
    const u32 index_bytes = table_word(VERTEX_PULL_TABLE_INDEX_BUFFER, 3);
    const u32 start = table_word(VERTEX_PULL_TABLE_DRAW, 0);
    const u32 base_vertex = table_word(VERTEX_PULL_TABLE_DRAW, 1);
    const u32 indexed = b.emit_inotequal(m_type_bool, index_bytes, m_const_u0);
    const u32 corner_base = b.emit_select(m_type_uint, indexed, base_vertex, start);

    // Instanced index pass and its decode draw (VERTEX_PULL_TABLE_DRAW words
    // 2 and 3): triangles per instance, and M, the indexes per instance --
    // an instance's indexes are instance * M + the index less the base,
    // M - 1 standing for every index past the vertex buffers (whose fetch
    // reads 0 there, as the index itself would). M is 0 for one instance.
    const u32 triangles = table_word(VERTEX_PULL_TABLE_DRAW, 2);
    const u32 modulus = table_word(VERTEX_PULL_TABLE_DRAW, 3);
    const u32 draw_instance = b.emit_load(m_type_uint, real_instance_var);
    const u32 base_instance = instance_args ? m_const_u0 : b.emit_load(m_type_uint, base_instance_var);
    const u32 instance_var = m_corner_instance_var;
    if (instance_var != 0) add_interface(instance_var);

    // This vertex's primitive and corner in the list being drawn.
    const u32 physical_vertex = b.emit_load(m_type_uint, draw_vertex);
    u32 vertex = physical_vertex;
    u32 real_corner = 0;
    if (pad_peers) {
        const u32 block = b.emit_udiv(m_type_uint, physical_vertex, cu(kCullPeerPaddedCornersPerBlock));
        const u32 local = b.emit_umod(m_type_uint, physical_vertex, cu(kCullPeerPaddedCornersPerBlock));
        const auto reached = [&](u32 at) {
            return b.emit_integer_compare(SpvOp::OpUGreaterThanEqual, m_type_bool, local, cu(at));
        };
        const auto in_padding = [&](u32 begin, u32 end) {
            return b.emit_logical(SpvOp::OpLogicalAnd, m_type_bool, reached(begin),
                                  b.emit_logical_not(m_type_bool, reached(end)));
        };
        real_corner = b.emit_logical_not(m_type_bool,
            b.emit_logical(SpvOp::OpLogicalOr, m_type_bool, in_padding(30u, 33u), in_padding(63u, 66u)));
        const u32 removed = b.emit_iadd(m_type_uint,
            b.emit_select(m_type_uint, reached(33u), cu(3u), m_const_u0),
            b.emit_select(m_type_uint, reached(66u), cu(3u), m_const_u0));
        vertex = b.emit_iadd(m_type_uint,
            b.emit_imul(m_type_uint, block, cu(kCullPeerRealCornersPerBlock)),
            b.emit_isub(m_type_uint, local, removed));
    }
    if (decode_draw) {
        // The index names the instance and the list's index.
        const u32 safe_modulus = b.emit_select(
            m_type_uint, b.emit_inotequal(m_type_bool, modulus, m_const_u0), modulus, cu(1u));
        const u32 instance = b.emit_udiv(m_type_uint, vertex, safe_modulus);
        const u32 raw = b.emit_umod(m_type_uint, vertex, safe_modulus);
        b.emit_store(vertex_var, b.emit_iadd(m_type_uint, raw, corner_base));
        b.emit_store(base_var, corner_base);
        if (instance_var != 0) {
            b.emit_store(instance_var, b.emit_iadd(m_type_uint, draw_instance, instance));
        }
        (void)b.emit_function_call(m_type_void, body);
        b.emit_return();
        b.emit_function_end();
        return true;
    }
    if (instance_var != 0) b.emit_store(instance_var, draw_instance);
    // The index pass runs once per primitive.
    const u32 primitive = index_pass ? vertex : b.emit_udiv(m_type_uint, vertex, cu(n));
    const u32 own = index_pass ? m_const_u0 : b.emit_umod(m_type_uint, vertex, cu(n));

    // The fetch vertex of list element `element`: an index of the view (0
    // past its SizeInBytes) plus BaseVertexLocation, or the element itself.
    const auto fetch_vertex = [&](u32 element) -> u32 {
        // Byte of the index: element * index_bytes, 64-bit.
        const u32 product = b.emit_umul_extended(m_type_add_carry, element,
                                                 index_bytes);
        const u32 byte = b.emit_composite_extract(m_type_uint, product, {0});
        const u32 byte_hi = b.emit_composite_extract(m_type_uint, product, {1});
        // byte + index_bytes <= size, without overflow.
        const u32 inside = b.emit_logical(
            SpvOp::OpLogicalAnd, m_type_bool,
            b.emit_logical(
                SpvOp::OpLogicalAnd, m_type_bool, indexed,
                b.emit_integer_compare(SpvOp::OpIEqual, m_type_bool, byte_hi,
                                       m_const_u0)),
            b.emit_logical(
                SpvOp::OpLogicalAnd, m_type_bool,
                b.emit_integer_compare(SpvOp::OpUGreaterThanEqual, m_type_bool,
                                       ib_size, index_bytes),
                b.emit_integer_compare(
                    SpvOp::OpULessThanEqual, m_type_bool, byte,
                    b.emit_isub(m_type_uint, ib_size, index_bytes))));
        const u32 read_block = b.allocate_id();
        const u32 skip_block = b.allocate_id();
        const u32 merge = b.allocate_id();
        b.emit_selection_merge(merge);
        b.emit_branch_conditional(inside, read_block, skip_block);
        b.emit_label_id(read_block);
        const u32 aligned = b.emit_bitwise_and(m_type_uint, byte, cu(~3u));
        const u32 sum = b.allocate_id();
        b.set_section(SpirvBuilder::Section::Functions);
        b.emit(SpvOp::OpIAddCarry, {m_type_add_carry, sum, ib_lo, aligned});
        const u32 address_lo = b.emit_composite_extract(m_type_uint, sum, {0});
        const u32 address_hi = b.emit_iadd(
            m_type_uint, ib_hi, b.emit_composite_extract(m_type_uint, sum, {1}));
        const u32 pointer = b.emit_bitcast(
            m_type_ptr_physical_uint,
            b.emit_composite_construct(m_type_uvec2, {address_lo, address_hi}));
        const u32 word = b.emit_load_aligned(m_type_uint, pointer, 4u);
        // A 16-bit index is the low or high half of its word.
        const u32 half = b.emit_bitwise_and(
            m_type_uint,
            b.emit_shift_right_logical(
                m_type_uint, word,
                b.emit_imul(m_type_uint,
                            b.emit_bitwise_and(m_type_uint, byte, cu(2u)),
                            cu(8u))),
            cu(0xFFFFu));
        const u32 index = b.emit_select(
            m_type_uint,
            b.emit_integer_compare(SpvOp::OpIEqual, m_type_bool, index_bytes,
                                   cu(2u)),
            half, word);
        b.emit_branch(merge);
        b.emit_label_id(skip_block);
        b.emit_branch(merge);
        b.emit_label_id(merge);
        const u32 read = b.emit_phi(m_type_uint,
                                    {{index, read_block}, {m_const_u0, skip_block}});
        return b.emit_select(m_type_uint, indexed,
                             b.emit_iadd(m_type_uint, read, base_vertex),
                             element);
    };

    // The element of the list corner `corner` of this primitive reads.
    const auto corner_element = [&](u32 corner) {
        return b.emit_iadd(
            m_type_uint, start,
            b.emit_iadd(m_type_uint, b.emit_imul(m_type_uint, primitive, cu(n)),
                        corner));
    };
    const auto cull_lanes_out = [&]() {
        std::vector<u32> lanes;
        for (const Cull& c : culls) {
            const u32 loaded = b.emit_load(c.type, c.var);
            const u32 bits_vec =
                c.type == m_type_uvec4 ? loaded : b.emit_bitcast(m_type_uvec4, loaded);
            lanes.push_back(
                vertex_cull_distance_out(b.emit_composite_extract(m_type_uint, bits_vec, {c.component})));
        }
        return lanes;
    };
    const auto any_of = [&](const std::vector<u32>& values) {
        u32 any = values[0];
        for (usize i = 1; i < values.size(); ++i) {
            any = b.emit_logical(SpvOp::OpLogicalOr, m_type_bool, any, values[i]);
        }
        return any;
    };

    if (instance_prepass) {
        // The fetch uses the original draw's first element and the original
        // absolute instance. Its result cannot vary across this instance.
        b.emit_store(vertex_var, fetch_vertex(start));
        b.emit_store(base_var, corner_base);
        u32 original_start = base_instance;
        if (instance_args) {
            // Each raster-off point owns a draw's row and output record.
            const u32 source_row = b.emit_iadd(m_type_uint, physical_vertex,
                cu(VERTEX_PULL_TABLE_ENTRIES * VERTEX_PULL_TABLE_ENTRY_WORDS));
            original_start = b.emit_load(m_type_uint, b.emit_access_chain(
                m_type_ptr_storage_buffer_uint, m_vertex_pull_table, {m_const_u0, source_row}));
            b.emit_store(base_instance_var, original_start);
            if (instance_var != 0) b.emit_store(instance_var, original_start);
        }
        (void)b.emit_function_call(m_type_void, cull_body);
        const u32 any_out = any_of(cull_lanes_out());
        if (instance_args) {
            const u32 keep_first = b.emit_select(m_type_uint, any_out, m_const_u0, cu(1u));
            const u32 second = b.allocate_id();
            const u32 skip = b.allocate_id();
            const u32 merge = b.allocate_id();
            const u32 two = b.emit_integer_compare(SpvOp::OpIEqual, m_type_bool, modulus, cu(2u));
            b.emit_selection_merge(merge);
            b.emit_branch_conditional(two, second, skip);
            b.emit_label_id(second);
            if (instance_var != 0) {
                b.emit_store(instance_var, b.emit_iadd(m_type_uint, original_start, cu(1u)));
            }
            (void)b.emit_function_call(m_type_void, cull_body);
            const u32 next_keep = b.emit_select(m_type_uint, any_of(cull_lanes_out()), m_const_u0, cu(1u));
            b.emit_branch(merge);
            b.emit_label_id(skip);
            b.emit_branch(merge);
            b.emit_label_id(merge);
            const u32 keep_second = b.emit_phi(m_type_uint, {{next_keep, second}, {m_const_u0, skip}});
            const u32 count = b.emit_iadd(m_type_uint, keep_first, keep_second);
            const u32 shift = b.emit_select(m_type_uint, any_out, keep_second, m_const_u0);
            const u32 first = b.emit_iadd(m_type_uint, original_start, shift);
            // Original indexStart is folded into the bound index-buffer byte offset.
            const std::array<u32, 5> arguments{triangles, count, m_const_u0, base_vertex, first};
            const u32 target_row = b.emit_imul(m_type_uint, physical_vertex, cu(arguments.size()));
            for (u32 word = 0; word < arguments.size(); ++word) {
                b.emit_store(b.emit_access_chain(m_type_ptr_storage_buffer_uint, flags_buffer,
                    {m_const_u0, b.emit_iadd(m_type_uint, target_row, cu(word))}), arguments[word]);
            }
        } else {
            const u32 rejected = b.emit_select(m_type_uint, any_out, cu(1u), m_const_u0);
            const u32 instance = b.emit_isub(m_type_uint, draw_instance, base_instance);
            b.emit_store(b.emit_access_chain(m_type_ptr_storage_buffer_uint, flags_buffer,
                                            {m_const_u0, instance}), rejected);
        }
        b.emit_store(m_position_output, culled_vertex_position());
        b.emit_return();
        b.emit_function_end();
        return true;
    }

    if (index_pass) {
        // The cull-only copy for every corner; the triangle's indexes, or a
        // degenerate triangle (corner 0's index three times), which the
        // rasterizer discards, as a culled primitive is.
        std::vector<u32> all_out;
        std::vector<u32> raw;
        const u32 instanced = b.emit_inotequal(m_type_bool, modulus, m_const_u0);
        for (u32 k = 0; k < n; ++k) {
            const u32 fetched = fetch_vertex(corner_element(cu(k)));
            b.emit_store(vertex_var, fetched);
            b.emit_store(base_var, corner_base);
            (void)b.emit_function_call(m_type_void, cull_body);
            const std::vector<u32> lanes = cull_lanes_out();
            if (k == 0) {
                all_out = lanes;
            } else {
                for (usize i = 0; i < culls.size(); ++i) {
                    all_out[i] = b.emit_logical(SpvOp::OpLogicalAnd, m_type_bool,
                                                all_out[i], lanes[i]);
                }
            }
            // The index the indexed draw reads: the fetched vertex less the
            // BaseVertexLocation it adds back (0 for a non-indexed list,
            // whose draw reads the vertex numbers themselves, as a
            // non-indexed draw's SV_VertexID is).
            const u32 plain = b.emit_isub(m_type_uint, fetched, base_vertex);
            // Instanced: instance * M + the index less its base, past the
            // buffers clamped to M - 1 (decoded back by the decode draw).
            const u32 relative = b.emit_isub(m_type_uint, fetched, corner_base);
            const u32 last = b.emit_isub(m_type_uint, modulus, cu(1u));
            const u32 clamped = b.emit_select(
                m_type_uint,
                b.emit_integer_compare(SpvOp::OpULessThan, m_type_bool, relative, last),
                relative, last);
            const u32 encoded = b.emit_iadd(
                m_type_uint,
                b.emit_imul(m_type_uint, b.emit_isub(m_type_uint, draw_instance, base_instance),
                            modulus),
                clamped);
            raw.push_back(b.emit_select(m_type_uint, instanced, encoded, plain));
        }
        const u32 culled_now = any_of(all_out);
        // Instanced: instance's triangles follow the earlier instances'.
        const u32 first_triangle = b.emit_select(
            m_type_uint, instanced,
            b.emit_imul(m_type_uint, b.emit_isub(m_type_uint, draw_instance, base_instance),
                        triangles),
            m_const_u0);
        for (u32 k = 0; k < n; ++k) {
            const u32 value = b.emit_select(m_type_uint, culled_now, raw[0], raw[k]);
            const u32 slot = b.emit_iadd(
                m_type_uint,
                b.emit_imul(m_type_uint, b.emit_iadd(m_type_uint, first_triangle, primitive),
                            cu(n)),
                cu(k));
            b.emit_store(b.emit_access_chain(m_type_ptr_storage_buffer_uint, index_out,
                                             {m_const_u0, slot}),
                         value);
        }
        b.emit_store(m_position_output,
                     b.emit_constant_composite(
                         m_type_vec4,
                         {b.emit_constant_float(m_type_float, 2.0f),
                          b.emit_constant_float(m_type_float, 2.0f),
                          b.emit_constant_float(m_type_float, 2.0f),
                          b.emit_constant_float(m_type_float, 1.0f)}));
        b.emit_return();
        b.emit_function_end();
        return true;
    }

    const auto write_clipped_outputs = [&] {
        const u32 zero = b.emit_constant_composite(m_type_uvec4,
                                                  {m_const_u0, m_const_u0, m_const_u0, m_const_u0});
        for (const auto& [reg, var] : m_output_vars) {
            if (var == m_position_output) continue;
            const u32 type = m_output_value_types.at(reg);
            b.emit_store(var, type == m_type_uvec4 ? zero : b.emit_bitcast(type, zero));
        }
        b.emit_store(m_position_output, culled_vertex_position());
    };
    if (instance_flags) {
        const u32 instance = b.emit_isub(m_type_uint, draw_instance, base_instance);
        const u32 rejected = b.emit_load(m_type_uint,
            b.emit_access_chain(m_type_ptr_storage_buffer_uint, flags_buffer, {m_const_u0, instance}));
        const u32 reject = b.emit_inotequal(m_type_bool, rejected, m_const_u0);
        const u32 hide = b.allocate_id();
        const u32 shade = b.allocate_id();
        b.emit_selection_merge(shade);
        b.emit_branch_conditional(reject, hide, shade);
        b.emit_label_id(hide);
        write_clipped_outputs();
        b.emit_return();
        b.emit_label_id(shade);
    }

    // Dummy triangles produce only a clipped position. All lanes rejoin
    // for the peer tests, where dummy lanes carry no draw identity.
    u32 own_ready = 0;
    if (pad_peers) {
        const u32 shade = b.allocate_id();
        const u32 dummy = b.allocate_id();
        own_ready = b.allocate_id();
        b.emit_selection_merge(own_ready);
        b.emit_branch_conditional(real_corner, shade, dummy);
        b.emit_label_id(dummy);
        write_clipped_outputs();
        b.emit_branch(own_ready);
        b.emit_label_id(shade);
    }
    // This vertex's own corner: the whole program, whose outputs it keeps.
    b.emit_store(vertex_var, fetch_vertex(own_only ? b.emit_iadd(m_type_uint, start, vertex)
                                                   : corner_element(own)));
    b.emit_store(base_var, corner_base);
    (void)b.emit_function_call(m_type_void, body);
    if (own_only) {
        if (!instance_flags) emit_culled_vertex_position(any_of(cull_lanes_out()));
        b.emit_return();
        b.emit_function_end();
        return true;
    }
    if (pad_peers) {
        b.emit_branch(own_ready);
        b.emit_label_id(own_ready);
    }
    const std::vector<u32> own_out = cull_lanes_out();
    u32 own_out_any = any_of(own_out);
    if (pad_peers) own_out_any = b.emit_logical(SpvOp::OpLogicalAnd, m_type_bool, real_corner, own_out_any);
    u32 needs_neighbors = own_out_any;
    // The verdict, 1 when culled: 0 unless the other corners are run.
    b.emit_store(culled_var, m_const_u0);
    // Read-only, lane-independent shaders give the same cull result when
    // a neighboring corner runs in its own lane. A draw's identity proves
    // that its input bindings and other uniform state are the same.
    if (share_peers) {
        m_result.vertex_cull_peers_emitted = true;
        b.emit_capability(SpvCapability::GroupNonUniform);
        b.emit_capability(SpvCapability::GroupNonUniformVote);
        b.emit_capability(SpvCapability::GroupNonUniformBallot);
        b.emit_capability(SpvCapability::GroupNonUniformArithmetic);
        b.emit_capability(SpvCapability::GroupNonUniformShuffle);
        const u32 scope = cu(kScopeSubgroup);
        const auto group = [&](SpvOp op, u32 type,
                               std::initializer_list<u32> operands) {
            b.set_section(SpirvBuilder::Section::Functions);
            const u32 id = b.allocate_id();
            std::vector<u32> words{type, id, scope};
            words.insert(words.end(), operands.begin(), operands.end());
            b.emit(op, words);
            return id;
        };
        const auto equal = [&](u32 a, u32 d) {
            return b.emit_integer_compare(SpvOp::OpIEqual, m_type_bool, a, d);
        };
        const auto both = [&](u32 a, u32 d) {
            return b.emit_logical(SpvOp::OpLogicalAnd, m_type_bool, a, d);
        };
        const auto word = [&](u32 value, u32 i) {
            return b.emit_composite_extract(m_type_uint, value, {i});
        };
        const u32 ballot = b.emit_group_ballot(m_type_uvec4, scope, equal(m_const_u0, m_const_u0));
        u32 full = equal(word(ballot, 0u), cu(UINT32_MAX));
        for (u32 i = 1; i < 4; ++i) full = both(full, equal(word(ballot, i), m_const_u0));
        const u32 draw_tag = table_word(VERTEX_PULL_TABLE_HEADER, 3u);
        const u32 draw_id = pad_peers ? b.emit_select(m_type_uint, real_corner, draw_tag, m_const_u0)
                                     : draw_tag;
        const u32 tagged = b.emit_inotequal(m_type_bool, draw_id, m_const_u0);
        const u32 group_out = group(SpvOp::OpGroupNonUniformAny, m_type_bool,
                                    {both(tagged, own_out_any)});
        const u32 inspect = b.allocate_id();
        const u32 no_peers = b.allocate_id();
        const u32 peer_merge = b.allocate_id();
        b.emit_selection_merge(peer_merge);
        b.emit_branch_conditional(both(full, group_out), inspect, no_peers);
        b.emit_label_id(inspect);
        const u32 lane = group(SpvOp::OpGroupNonUniformIAdd, m_type_uint,
                               {kGroupExclusiveScan, cu(1u)});
        const u32 first_lane = b.emit_isub(m_type_uint, lane, own);
        const u32 first_vertex = b.emit_isub(m_type_uint, vertex, own);
        const u32 in_group = b.emit_integer_compare(SpvOp::OpULessThan, m_type_bool,
                                                    first_lane, cu(30u));
        u32 out_mask = m_const_u0;
        for (u32 i = 0; i < own_out.size(); ++i) {
            out_mask = b.emit_bitwise_or(m_type_uint, out_mask,
                b.emit_select(m_type_uint, own_out[i], cu(1u << i), m_const_u0));
        }
        const u32 payload = b.emit_composite_construct(m_type_uvec4,
                                                       {draw_id, draw_instance, vertex, out_mask});
        u32 match = both(in_group, tagged);
        for (u32 k = 1; k < n; ++k) {
            const u32 other = b.emit_umod(m_type_uint, b.emit_iadd(m_type_uint, own, cu(k)), cu(n));
            const u32 target = b.emit_select(m_type_uint, in_group,
                                             b.emit_iadd(m_type_uint, first_lane, other), lane);
            const u32 peer = group(SpvOp::OpGroupNonUniformShuffle, m_type_uvec4, {payload, target});
            match = both(match, equal(word(peer, 0u), draw_id));
            match = both(match, equal(word(peer, 1u), draw_instance));
            match = both(match, equal(word(peer, 2u),
                                      b.emit_iadd(m_type_uint, first_vertex, other)));
            out_mask = b.emit_bitwise_and(m_type_uint, out_mask, word(peer, 3u));
        }
        b.emit_store(culled_var, b.emit_select(m_type_uint,
            both(match, b.emit_inotequal(m_type_bool, out_mask, m_const_u0)), cu(1u), m_const_u0));
        b.emit_branch(peer_merge);
        b.emit_label_id(no_peers);
        const u32 unmatched = b.emit_inotequal(m_type_bool, m_const_u0, m_const_u0);
        b.emit_branch(peer_merge);
        b.emit_label_id(peer_merge);
        const u32 shared = b.emit_phi(m_type_bool, {{match, inspect}, {unmatched, no_peers}});
        needs_neighbors = both(own_out_any, b.emit_logical_not(m_type_bool, shared));
    }
    const u32 others_block = b.allocate_id();
    const u32 verdict_merge = b.allocate_id();
    b.emit_selection_merge(verdict_merge);
    b.emit_branch_conditional(needs_neighbors, others_block, verdict_merge);
    b.emit_label_id(others_block);
    {
        // The cull-only copy stores the registers the cull distances sit
        // in, which may hold other values too (clip distances): this
        // vertex's own are put back after the other corners.
        std::vector<std::pair<u32, u32>> saved;  // {var, value}
        for (const Cull& c : culls) {
            if (std::none_of(saved.begin(), saved.end(),
                             [&](const auto& v) { return v.first == c.var; })) {
                saved.emplace_back(c.var, b.emit_load(c.type, c.var));
            }
        }
        // all_out[i]: cull distance i is out at every corner run so far.
        std::vector<u32> all_out = own_out;
        for (u32 k = 1; k < n; ++k) {
            const u32 corner = b.emit_umod(
                m_type_uint, b.emit_iadd(m_type_uint, own, cu(k)), cu(n));
            b.emit_store(vertex_var, fetch_vertex(corner_element(corner)));
            b.emit_store(base_var, corner_base);
            (void)b.emit_function_call(m_type_void, cull_body);
            const std::vector<u32> lanes = cull_lanes_out();
            for (usize i = 0; i < culls.size(); ++i) {
                all_out[i] = b.emit_logical(SpvOp::OpLogicalAnd, m_type_bool,
                                            all_out[i], lanes[i]);
            }
        }
        for (const auto& [var, value] : saved) b.emit_store(var, value);
        b.emit_store(culled_var,
                     b.emit_select(m_type_uint, any_of(all_out), cu(1u), m_const_u0));
        b.emit_branch(verdict_merge);
    }
    b.emit_label_id(verdict_merge);
    const u32 culled = b.emit_inotequal(m_type_bool, b.emit_load(m_type_uint, culled_var),
                                        m_const_u0);
    emit_culled_vertex_position(culled);
    b.emit_return();
    b.emit_function_end();
    return true;
}

}  // namespace vitreo::graphics::dxbc_spirv_detail
