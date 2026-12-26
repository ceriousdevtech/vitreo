// SPDX-License-Identifier: LGPL-2.1-only

/// @file dxbc_to_spirv_op_atomic.cpp
/// @brief UAV and TGSM atomic opcodes.

#include "graphics/shaders/dxbc_to_spirv_internal.hpp"

namespace vitreo::graphics::dxbc_spirv_detail {

// D3D11.3 22.17.19–22.17.28 (Learn imm_atomic_*): "Out of bounds addressing
// on u# or g# causes an undefined result to be returned to the shader in
// dst0." No numeric value is stated, and tools/oracle_probe has no
// measurement, so the result is OpUndef rather than a chosen constant.
u32 emit_undefined(SpirvBuilder& builder, u32 type) {
    builder.set_section(SpirvBuilder::Section::TypesGlobals);
    const u32 id = builder.allocate_id();
    builder.emit(SpvOp::OpUndef, {type, id});
    builder.set_section(SpirvBuilder::Section::Functions);
    return id;
}

/// What one step of translate_atomic_memory hands the next.
struct DxbcTranslator::AtomicOpState {
    bool returns_original = false;
    bool compares = false;
    Sm4Operand original, memory, address, source, source1;

    // Resolve the word array. A raw UAV and groupshared memory are byte
    // addressed; a structured UAV multiplies the element index by its
    // stride. Both end at a 32-bit word index.
    u32 target_var = 0;
    u32 pointer_type = 0;
    bool indexed_through_member = false;
    u32 stride = 0;
    // A typed UAV is a storage image, not a word array: the texel is
    // reached with OpImageTexelPointer rather than by scaling a byte
    // address, so it needs its own path. Learn (Interlocked*): atomics on
    // a typed UAV are legal for 32-bit integer views only.
    bool typed_uav = false;
    bool window_uint_alias = false;
    u32 typed_uav_image_var = 0;
    u32 typed_uav_scalar_type = 0;
    u32 typed_uav_pointer_type = 0;
    // A bool id, 0 when this access is not bounds-checked. Typed buffer
    // views set it from the element count (typed_buffer_bias). Raw and
    // structured views set it from buffer_word_in_bounds, the same word
    // test ld_raw / store_raw use.
    u32 atomic_in_view = 0;

    u32 address_bits = 0, value_bits = 0, compare_bits = 0;
    u32 address_uvec4 = 0;
    u32 atomic_type = 0;
    u32 operand = 0;
    bool leader_gated = false;
    SpvOp atomic_op = SpvOp::OpAtomicIAdd;
    u32 comparator_uint = 0;
    u32 operand_uint = 0;
    u32 comparator = 0;
    u32 scope = 0;
    u32 semantics = 0;

    // A typed buffer view read as raw memory (kTypedBufferRaw) has no
    // texture: its atomic runs on the element's word in the buffer.
    TypedRawSplit raw_view;
    TypedRawSplit alias_guard;
    u32 pointer = 0;
    u32 word_index = 0;
    // The raw/structured access chain is emitted in the in-bounds block
    // so an index past the view is never formed.
    bool guard_word = false;
    u32 previous = 0;
};

bool DxbcTranslator::translate_atomic_operation(u32 /*opcode_token*/,
                                                Sm4Opcode opcode,
                                                u32 /*sample_controls*/) {
    switch (opcode) {
    case Sm4Opcode::IMM_ATOMIC_ALLOC:
    case Sm4Opcode::IMM_ATOMIC_CONSUME:
        if (!translate_atomic_counter(opcode)) return false;
        break;

    case Sm4Opcode::ATOMIC_AND:
    case Sm4Opcode::ATOMIC_OR:
    case Sm4Opcode::ATOMIC_XOR:
    case Sm4Opcode::ATOMIC_CMP_STORE:
    case Sm4Opcode::IMM_ATOMIC_CMP_EXCH:
    case Sm4Opcode::ATOMIC_IADD:
    case Sm4Opcode::ATOMIC_IMAX:
    case Sm4Opcode::ATOMIC_IMIN:
    case Sm4Opcode::ATOMIC_UMAX:
    case Sm4Opcode::ATOMIC_UMIN:
    case Sm4Opcode::IMM_ATOMIC_IADD:
    case Sm4Opcode::IMM_ATOMIC_AND:
    case Sm4Opcode::IMM_ATOMIC_OR:
    case Sm4Opcode::IMM_ATOMIC_XOR:
    case Sm4Opcode::IMM_ATOMIC_EXCH:
    case Sm4Opcode::IMM_ATOMIC_UMAX:
    case Sm4Opcode::IMM_ATOMIC_UMIN:
    case Sm4Opcode::IMM_ATOMIC_IMAX:
    case Sm4Opcode::IMM_ATOMIC_IMIN:
        if (!translate_atomic_memory(opcode)) return false;
        break;

    default:
        return fail("Unsupported opcode: " +
                    std::to_string(static_cast<u32>(opcode)));
    }

    return true;
}

bool DxbcTranslator::translate_atomic_counter(Sm4Opcode opcode) {
    // Learn (imm_atomic_alloc / imm_atomic_consume, sm5 asm):
    //   imm_atomic_alloc   dest[.mask], dstUAV -- increment the hidden
    //                      counter, return the ORIGINAL value;
    //   imm_atomic_consume dest[.mask], dstUAV -- decrement it, return
    //                      the NEW value.
    // The count wraps either way. The counter was declared with the UAVs
    // (scan_uav_counters).
    Sm4Operand destination, uav;
    if (!m_decoder.decode_operand(destination) ||
        !m_decoder.decode_operand(uav)) {
        return fail("ATOMIC: bad counter operands");
    }
    const auto counter = m_uav_counter_vars.find(uav.index0);
    if (uav.type != Sm4OperandType::UnorderedAccessView ||
        counter == m_uav_counter_vars.end()) {
        return fail("ATOMIC: counter operand is not a declared u#");
    }
    const u32 pointer = m_builder.emit_access_chain(
        m_type_ptr_storage_buffer_uint, counter->second,
        {m_builder.emit_constant_int(m_type_uint, 0u)});
    const bool consume = opcode == Sm4Opcode::IMM_ATOMIC_CONSUME;
    const u32 one = m_builder.emit_constant_int(m_type_uint, 1u);
    // Only the pixel's own invocation moves the counter
    // (m_uav_leader_var); the others step it by 0, which reads it.
    const u32 step = m_uav_leader_var == 0
        ? one
        : m_builder.emit_select(m_type_uint, load_uav_leader(), one,
                                m_builder.emit_constant_int(m_type_uint,
                                                            0u));
    // Device scope, Relaxed, as for the other SM5 atomics.
    u32 value = m_builder.emit_atomic_rmw(
        consume ? SpvOp::OpAtomicISub : SpvOp::OpAtomicIAdd, m_type_uint,
        pointer, m_builder.emit_constant_int(m_type_uint, 1u),
        m_builder.emit_constant_int(m_type_uint, 0u), step);
    // OpAtomicISub returns the original; consume reports the new value.
    if (consume) value = m_builder.emit_isub(m_type_uint, value, one);
    const u32 splat = m_builder.emit_composite_construct(
        m_type_uvec4, {value, value, value, value});
    if (!store_vec4(destination,
                    m_builder.emit_bitcast(m_type_vec4, splat))) {
        return false;
    }
    return true;
}

bool DxbcTranslator::translate_atomic_memory(Sm4Opcode opcode) {
    AtomicOpState s;
    if (!atomic_decode_operands(s, opcode)) return false;
    if (!atomic_resolve_target(s, opcode)) return false;
    if (!atomic_load_operands(s, opcode)) return false;
    if (s.typed_uav) {
        atomic_typed_pointer(s);
    } else {
        atomic_word_pointer(s);
    }
    atomic_emit_guarded(s, opcode);
    if (s.atomic_type != m_type_uint) {
        s.previous = m_builder.emit_bitcast(m_type_uint, s.previous);
    }
    s.previous = typed_raw_end(s.alias_guard, m_type_uint, s.previous);
    s.previous = typed_raw_end(s.raw_view, m_type_uint, s.previous);
    if (s.returns_original) {
        const u32 splat = m_builder.emit_composite_construct(
            m_type_uvec4, {s.previous, s.previous, s.previous, s.previous});
        if (!store_vec4(s.original,
                        m_builder.emit_bitcast(m_type_vec4, splat))) {
            return false;
        }
    }
    return true;
}

bool DxbcTranslator::atomic_decode_operands(AtomicOpState& s,
                                            Sm4Opcode opcode) {
    // Microsoft Learn (Interlocked* / atomic_*): the atomic_ forms are
    //   atomic_op dstMemory, dstAddress, src0
    // and the imm_atomic_ forms prepend a destination register that
    // receives the value *before* the operation. Both address a raw or
    // structured UAV, or groupshared memory, as 32-bit words.
    s.returns_original =
        opcode == Sm4Opcode::IMM_ATOMIC_IADD ||
        opcode == Sm4Opcode::IMM_ATOMIC_AND ||
        opcode == Sm4Opcode::IMM_ATOMIC_OR ||
        opcode == Sm4Opcode::IMM_ATOMIC_XOR ||
        opcode == Sm4Opcode::IMM_ATOMIC_EXCH ||
        opcode == Sm4Opcode::IMM_ATOMIC_CMP_EXCH ||
        opcode == Sm4Opcode::IMM_ATOMIC_UMAX ||
        opcode == Sm4Opcode::IMM_ATOMIC_UMIN ||
        opcode == Sm4Opcode::IMM_ATOMIC_IMAX ||
        opcode == Sm4Opcode::IMM_ATOMIC_IMIN;
    // The two compare forms carry an extra source: src0 is the value the
    // memory is compared against and src1 the value written on a match.
    s.compares = opcode == Sm4Opcode::ATOMIC_CMP_STORE ||
                 opcode == Sm4Opcode::IMM_ATOMIC_CMP_EXCH;
    if (s.returns_original && !m_decoder.decode_operand(s.original)) {
        return fail("ATOMIC: bad destination operand");
    }
    if (!m_decoder.decode_operand(s.memory) ||
        !m_decoder.decode_operand(s.address) ||
        !m_decoder.decode_operand(s.source)) {
        return fail("ATOMIC: bad operands");
    }
    if (s.compares && !m_decoder.decode_operand(s.source1)) {
        return fail("ATOMIC: bad compare operands");
    }
    if (s.memory.modifier != 0u || s.address.modifier != 0u ||
        s.source.modifier != 0u || (s.compares && s.source1.modifier != 0u)) {
        return fail("ATOMIC: unsupported source modifier");
    }
    return true;
}

bool DxbcTranslator::atomic_resolve_target(AtomicOpState& s,
                                           Sm4Opcode opcode) {
    const Sm4Operand& memory = s.memory;
    if (memory.type == Sm4OperandType::UnorderedAccessView) {
        const auto raw = m_raw_uav_vars.find(memory.index0);
        const auto structured = m_structured_uav_vars.find(memory.index0);
        const auto typed = m_uav_vars.find(memory.index0);
        if (raw != m_raw_uav_vars.end()) {
            s.target_var = raw->second;
        } else if (structured != m_structured_uav_vars.end()) {
            s.target_var = structured->second;
            s.stride = m_structured_uav_strides[memory.index0];
        } else if (typed != m_uav_vars.end()) {
            const auto* range = find_range(DxbcRegisterClass::UnorderedAccess, memory.index0);
            s.window_uint_alias = range != nullptr && range->heap_window_uint_alias;
            const auto return_type = m_uav_return_types.find(memory.index0);
            const u32 kind = s.window_uint_alias ? 4u
                             : return_type == m_uav_return_types.end() ? 5u
                                                                     : return_type->second;
            if (kind != 3u && kind != 4u) {
                return fail("ATOMIC: typed UAV u" +
                            std::to_string(memory.index0) +
                            " is not an integer view; D3D allows typed "
                            "atomics on R32_UINT/R32_SINT only");
            }
            if ((s.window_uint_alias || m_uav_float_bits_slots.contains(memory.index0)) &&
                opcode != Sm4Opcode::IMM_ATOMIC_EXCH &&
                opcode != Sm4Opcode::IMM_ATOMIC_CMP_EXCH &&
                opcode != Sm4Opcode::ATOMIC_CMP_STORE) {
                // A float view takes exchange and the bitwise compare
                // forms only (D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_EXCHANGE
                // of R32_FLOAT; shader model 6.6 *FloatBitwise).
                return fail("ATOMIC: typed UAV u" +
                            std::to_string(memory.index0) +
                            " is a float view; only exchange and the "
                            "bitwise compare forms apply to it");
            }
            s.typed_uav = true;
            s.typed_uav_image_var = s.window_uint_alias
                ? heap_window_uint_alias_pointer(memory, *range) : typed->second;
            if (s.typed_uav_image_var == 0) return false;
            if (legacy_atomic_uav(memory.index0)) {
                s.target_var = typed->second;
                s.typed_uav_scalar_type = m_type_uint;
            } else {
                s.typed_uav_scalar_type = kind == 4u ? m_type_uint : m_type_int;
                s.typed_uav_pointer_type = kind == 4u ? m_type_ptr_image_uint
                                                     : m_type_ptr_image_int;
                m_result.uses_typed_uav_atomics = true;
            }
        } else {
            return fail("ATOMIC: undeclared u" +
                        std::to_string(memory.index0));
        }
        s.pointer_type = m_type_ptr_storage_buffer_uint;
        s.indexed_through_member = true;
    } else if (memory.type == Sm4OperandType::ThreadGroupSharedMemory) {
        if (m_result.stage != ShaderStage::Compute) {
            return fail("ATOMIC: groupshared memory outside compute");
        }
        const auto found = m_tgsm_vars.find(memory.index0);
        if (found == m_tgsm_vars.end()) {
            return fail("ATOMIC: undeclared g" +
                        std::to_string(memory.index0));
        }
        s.target_var = found->second;
        const auto stride_it = m_tgsm_strides.find(memory.index0);
        if (stride_it != m_tgsm_strides.end()) s.stride = stride_it->second;
        s.pointer_type = m_type_ptr_workgroup_uint;
    } else {
        return fail("ATOMIC: target is not a u# or g# operand");
    }
    return true;
}

bool DxbcTranslator::atomic_load_operands(AtomicOpState& s,
                                          Sm4Opcode opcode) {
    if (!load_vec4(s.address, s.address_bits)) return false;
    if (s.typed_uav && m_uav_1d.contains(s.memory.index0)) {
        s.address_bits = widen_1d_address(
            s.address_bits, m_array_uav_slots.contains(s.memory.index0),
            false);
    }
    if (s.compares) {
        if (!load_vec4(s.source, s.compare_bits)) return false;
        if (!load_vec4(s.source1, s.value_bits)) return false;
    } else if (!load_vec4(s.source, s.value_bits)) {
        return false;
    }
    s.address_uvec4 = m_builder.emit_bitcast(m_type_uvec4, s.address_bits);
    // The scalar type the atomic operates in. A word array is always
    // uint; a typed UAV's pointee is the image's own sampled type, and a
    // SPIR-V atomic's result type must match the pointer it is given.
    s.atomic_type = s.typed_uav ? s.typed_uav_scalar_type : m_type_uint;
    s.operand = m_builder.emit_composite_extract(
        m_type_uint, m_builder.emit_bitcast(m_type_uvec4, s.value_bits),
        {0u});
    // An imm_atomic_* outside the pixel's own invocation
    // (m_uav_leader_var) applies the operation's identity, so it returns
    // the location's value without changing it. exch has no identity and
    // compare-exchange keeps its compare value; both are handled below.
    s.leader_gated = m_uav_leader_var != 0 && s.returns_original;
    if (s.leader_gated && !s.compares &&
        opcode != Sm4Opcode::IMM_ATOMIC_EXCH) {
        const u32 identity =
            opcode == Sm4Opcode::IMM_ATOMIC_AND ||
                    opcode == Sm4Opcode::IMM_ATOMIC_UMIN
                ? 0xFFFFFFFFu
            : opcode == Sm4Opcode::IMM_ATOMIC_IMAX ? 0x80000000u
            : opcode == Sm4Opcode::IMM_ATOMIC_IMIN ? 0x7FFFFFFFu
                                                   : 0u;
        s.operand = m_builder.emit_select(
            m_type_uint, load_uav_leader(), s.operand,
            m_builder.emit_constant_int(m_type_uint, identity));
    }

    SpvOp atomic_op = SpvOp::OpAtomicIAdd;
    switch (opcode) {
    case Sm4Opcode::ATOMIC_AND:
    case Sm4Opcode::IMM_ATOMIC_AND: atomic_op = SpvOp::OpAtomicAnd; break;
    case Sm4Opcode::ATOMIC_OR:
    case Sm4Opcode::IMM_ATOMIC_OR: atomic_op = SpvOp::OpAtomicOr; break;
    case Sm4Opcode::ATOMIC_XOR:
    case Sm4Opcode::IMM_ATOMIC_XOR: atomic_op = SpvOp::OpAtomicXor; break;
    case Sm4Opcode::ATOMIC_IMAX:
    case Sm4Opcode::IMM_ATOMIC_IMAX: atomic_op = SpvOp::OpAtomicSMax; break;
    case Sm4Opcode::ATOMIC_IMIN:
    case Sm4Opcode::IMM_ATOMIC_IMIN: atomic_op = SpvOp::OpAtomicSMin; break;
    case Sm4Opcode::ATOMIC_UMAX:
    case Sm4Opcode::IMM_ATOMIC_UMAX: atomic_op = SpvOp::OpAtomicUMax; break;
    case Sm4Opcode::ATOMIC_UMIN:
    case Sm4Opcode::IMM_ATOMIC_UMIN: atomic_op = SpvOp::OpAtomicUMin; break;
    case Sm4Opcode::IMM_ATOMIC_EXCH:
        atomic_op = SpvOp::OpAtomicExchange;
        break;
    default: atomic_op = SpvOp::OpAtomicIAdd; break;
    }
    s.atomic_op = atomic_op;
    // The compare value (compare forms): the memory is compared against
    // it, and an invocation outside the leader writes it back, a read.
    if (s.compares) {
        s.comparator_uint = m_builder.emit_composite_extract(
            m_type_uint,
            m_builder.emit_bitcast(m_type_uvec4, s.compare_bits), {0u});
        if (s.leader_gated) {
            s.operand = m_builder.emit_select(m_type_uint, load_uav_leader(),
                                              s.operand, s.comparator_uint);
        }
    }
    s.operand_uint = s.operand;
    s.comparator = s.comparator_uint;
    if (s.atomic_type != m_type_uint) {
        // D3D's atomic operand is 32 raw bits; reinterpreting is correct
        // where converting would not be.
        s.operand = m_builder.emit_bitcast(s.atomic_type, s.operand);
        if (s.compares) {
            s.comparator = m_builder.emit_bitcast(s.atomic_type, s.comparator);
        }
    }
    // Device scope, Relaxed semantics: D3D's atomics are globally atomic
    // but impose no ordering on other memory operations.
    s.scope = m_builder.emit_constant_int(m_type_uint, 1u);
    s.semantics = m_builder.emit_constant_int(m_type_uint, 0u);
    return true;
}

void DxbcTranslator::atomic_typed_pointer(AtomicOpState& s) {
    const Sm4Operand& memory = s.memory;
    const u32 address_uvec4 = s.address_uvec4;
    // The coordinate shape is the same one ld_uav_typed /
    // store_uav_typed use: one element index for a Dim=Buffer UAV, an
    // (x, y) texel for a Texture2D, and (x, y, slice-or-z) for an
    // arrayed or volume one, where the array layer is part of the
    // coordinate.
    const bool buffer_uav = m_buffer_uav_slots.contains(memory.index0);
    const bool three_component_uav =
        m_volume_uav_slots.contains(memory.index0) ||
        m_array_uav_slots.contains(memory.index0);
    u32 coordinate =
        buffer_uav
            ? m_builder.emit_composite_extract(m_type_uint,
                                               address_uvec4, {0u})
        : three_component_uav
            ? m_builder.emit_vector_shuffle(m_type_uvec3,
                                            address_uvec4,
                                            address_uvec4,
                                            {0u, 1u, 2u})
            : m_builder.emit_vector_shuffle(m_type_uvec2,
                                            address_uvec4,
                                            address_uvec4, {0u, 1u});
    if (legacy_atomic_uav(memory.index0)) {
        s.word_index = coordinate;
        s.atomic_in_view = m_builder.emit_integer_compare(
            SpvOp::OpULessThan, m_type_bool, coordinate,
            typed_buffer_entry(true, memory.index0));
        s.guard_word = true;
        return;
    }
    if (m_volume_uav_slots.contains(memory.index0)) {
        // A W-slice window: z from its first slice; past its size
        // the address leaves the texture, as any out-of-range
        // typed-UAV atomic does.
        u32 outside = 0;
        coordinate =
            volume_uav_window(memory.index0, coordinate, outside);
        if (outside != 0) {
            const u32 beyond =
                m_builder.emit_constant_int(m_type_uint, 0xFFFFFFFFu);
            coordinate = m_builder.emit_select(
                m_type_uvec3,
                m_builder.emit_composite_construct(
                    m_type_bvec3, {outside, outside, outside}),
                m_builder.emit_composite_construct(
                    m_type_uvec3, {beyond, beyond, beyond}),
                coordinate);
        }
    }
    if (buffer_uav) {
        s.raw_view = typed_raw_begin(true, memory.index0);
        if (s.raw_view.active) {
            typed_raw_else(
                s.raw_view,
                typed_raw_atomic(memory.index0, coordinate, s.atomic_op,
                                 s.compares, s.operand_uint,
                                 s.comparator_uint, s.leader_gated,
                                 s.scope, s.semantics));
        }
    }
    if (s.window_uint_alias) {
        s.alias_guard = begin_typed_view_split(
            descriptor_is_null(true, memory.index0, /*uint_alias=*/true));
        typed_raw_else(s.alias_guard, m_const_u0);
    }
    if (buffer_uav) {
        // A buffer view's element bias (typed_buffer_bias): element
        // i is texel i + bias. An i at or past NumElements (tested on
        // i, so none wraps in front of the view) runs no atomic at
        // all: nothing is written and an imm_atomic returns 0 (see
        // atomic_in_view below).
        const u32 entry = typed_buffer_entry(true, memory.index0);
        if (entry != 0) {
            const u32 bias = typed_buffer_bias(entry);
            u32 image_type = 0, vector_type = 0;
            typed_uav_types(memory.index0, true, image_type,
                            vector_type);
            if (s.window_uint_alias) image_type = m_type_storage_buffer_image_uint;
            const u32 count = typed_buffer_count(
                m_builder.emit_load(image_type, s.typed_uav_image_var),
                bias);
            s.atomic_in_view = m_builder.emit_integer_compare(
                SpvOp::OpULessThan, m_type_bool, coordinate, count);
            // The texel pointer of an index past the view is never
            // dereferenced; it names the view's first element.
            coordinate = m_builder.emit_iadd(
                m_type_uint,
                m_builder.emit_select(m_type_uint, s.atomic_in_view,
                                      coordinate, m_const_u0),
                bias);
        }
    }
    // Sample must be 0 for a non-multisampled image, and a typed UAV
    // is never multisampled.
    const u32 sample = m_builder.emit_constant_int(m_type_uint, 0u);
    s.pointer = m_builder.emit_image_texel_pointer(
        s.typed_uav_pointer_type, s.typed_uav_image_var, coordinate,
        sample);
}

void DxbcTranslator::atomic_word_pointer(AtomicOpState& s) {
    const Sm4Operand& memory = s.memory;
    const u32 address_uvec4 = s.address_uvec4;
    u32 byte_index = m_builder.emit_composite_extract(
        m_type_uint, address_uvec4, {0u});
    if (s.stride != 0u) {
        // A structured target addresses element * stride + byteOffset,
        // and the second address component carries that byte offset.
        const u32 offset = m_builder.emit_composite_extract(
            m_type_uint, address_uvec4, {1u});
        byte_index = m_builder.emit_iadd(
            m_type_uint,
            m_builder.emit_imul(
                m_type_uint, byte_index,
                m_builder.emit_constant_int(m_type_uint, s.stride)),
            offset);
    }
    s.word_index = m_builder.emit_shift_right_logical(
        m_type_uint, byte_index,
        m_builder.emit_constant_int(m_type_uint, 2u));
    // D3D11.3 7.13: every atomic has the same out-of-bounds behavior.
    // 22.17.8–22.17.16 and 22.17.19–22.17.28: "Out of bounds addressing
    // on u# causes nothing to be written to memory, except: If the u#
    // is structured, and byte offset into the struct (second component
    // of the address) is causing the out of bounds access, then the
    // entire contents of the UAV become undefined." The word test is
    // the one loads and stores already apply (buffer_word_in_bounds):
    // a push-block size of 0 means the size is unknown, and a
    // descriptor-table size of 0 is an empty view. A structured byte
    // offset that lands on a word still inside the view is the spec's
    // undefined-UAV case; the atomic runs, matching ld/store.
    if (memory.type == Sm4OperandType::UnorderedAccessView &&
        guards_buffer(memory)) {
        s.atomic_in_view =
            buffer_word_in_bounds(true, memory.index0, s.word_index);
        s.guard_word = true;
    }
    if (!s.guard_word) {
        const u32 member = m_builder.emit_constant_int(m_type_uint, 0u);
        s.pointer = s.indexed_through_member
                        ? m_builder.emit_access_chain(
                              s.pointer_type, s.target_var,
                              {member, s.word_index})
                        : m_builder.emit_access_chain(s.pointer_type,
                                                      s.target_var,
                                                      {s.word_index});
    }
}

void DxbcTranslator::atomic_emit_guarded(AtomicOpState& s, Sm4Opcode opcode) {
    const u32 atomic_type = s.atomic_type;
    const u32 scope = s.scope;
    const u32 semantics = s.semantics;
    // An index past a typed buffer view runs no atomic (atomic_in_view).
    u32 guard_body_end = 0, guard_outside = 0, guard_merge = 0;
    if (s.atomic_in_view != 0) {
        const u32 body = m_builder.allocate_id();
        guard_body_end = m_builder.allocate_id();
        guard_outside = m_builder.allocate_id();
        guard_merge = m_builder.allocate_id();
        m_builder.emit_selection_merge(guard_merge);
        m_builder.emit_branch_conditional(s.atomic_in_view, body,
                                          guard_outside);
        m_builder.emit_label_id(body);
        if (s.guard_word) {
            const u32 member = m_builder.emit_constant_int(m_type_uint, 0u);
            s.pointer = s.indexed_through_member
                            ? m_builder.emit_access_chain(
                                  s.pointer_type, s.target_var,
                                  {member, s.word_index})
                            : m_builder.emit_access_chain(s.pointer_type,
                                                          s.target_var,
                                                          {s.word_index});
        }
    }
    u32 previous = 0;
    if (s.compares) {
        previous = m_builder.emit_atomic_compare_exchange(
            atomic_type, s.pointer, scope, semantics, semantics, s.operand,
            s.comparator);
    } else if (s.leader_gated && opcode == Sm4Opcode::IMM_ATOMIC_EXCH) {
        // The other invocations read with a compare-exchange whose
        // compare and write values are equal.
        const u32 exchange_block = m_builder.allocate_id();
        const u32 read_block = m_builder.allocate_id();
        const u32 merge_block = m_builder.allocate_id();
        const u32 leader = load_uav_leader();
        m_builder.emit_selection_merge(merge_block);
        m_builder.emit_branch_conditional(leader, exchange_block,
                                          read_block);
        m_builder.emit_label_id(exchange_block);
        const u32 exchanged = m_builder.emit_atomic_rmw(
            s.atomic_op, atomic_type, s.pointer, scope, semantics, s.operand);
        m_builder.emit_branch(merge_block);
        m_builder.emit_label_id(read_block);
        const u32 zero = m_builder.emit_constant_int(atomic_type, 0u);
        const u32 read = m_builder.emit_atomic_compare_exchange(
            atomic_type, s.pointer, scope, semantics, semantics, zero, zero);
        m_builder.emit_branch(merge_block);
        m_builder.emit_label_id(merge_block);
        previous = m_builder.emit_phi(
            atomic_type, {{exchanged, exchange_block}, {read, read_block}});
    } else {
        previous = m_builder.emit_atomic_rmw(
            s.atomic_op, atomic_type, s.pointer, scope, semantics, s.operand);
    }
    if (s.atomic_in_view != 0) {
        // The atomic's own block may end in a nested merge: a block of
        // its own names the predecessor the phi needs.
        m_builder.emit_branch(guard_body_end);
        m_builder.emit_label_id(guard_body_end);
        m_builder.emit_branch(guard_merge);
        m_builder.emit_label_id(guard_outside);
        m_builder.emit_branch(guard_merge);
        m_builder.emit_label_id(guard_merge);
        // Typed buffer views keep the 0 this path already returned for
        // the undefined immediate result. Raw and structured immediate
        // atomics follow the sentence above: the result is undefined, so
        // the out-of-bounds value is OpUndef. atomic_* returns nothing
        // (22.17.8–22.17.16, "Nothing is returned to the shader"); that
        // phi value is not stored.
        const u32 outside_result =
            s.typed_uav ? m_builder.emit_constant_int(atomic_type, 0u)
                        : emit_undefined(m_builder, atomic_type);
        previous = m_builder.emit_phi(
            atomic_type,
            {{previous, guard_body_end},
             {outside_result, guard_outside}});
    }
    s.previous = previous;
}

} // namespace vitreo::graphics::dxbc_spirv_detail
