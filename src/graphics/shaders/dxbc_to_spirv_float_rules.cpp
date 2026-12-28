// SPDX-License-Identifier: LGPL-2.1-only

/// @file dxbc_to_spirv_float_rules.cpp
/// @brief Immediate and float-rule helpers.

#include "graphics/shaders/dxbc_to_spirv_internal.hpp"

namespace vitreo::graphics::dxbc_spirv_detail {

u32 DxbcTranslator::make_vec4_imm(float x, float y, float z, float w) {
    return m_builder.emit_constant_composite(
        m_type_vec4,
        {m_builder.emit_constant_float(m_type_float, x),
         m_builder.emit_constant_float(m_type_float, y),
         m_builder.emit_constant_float(m_type_float, z),
         m_builder.emit_constant_float(m_type_float, w)});
}

u32 DxbcTranslator::make_uvec4_imm(u32 x, u32 y, u32 z, u32 w) {
    return m_builder.emit_constant_composite(
        m_type_uvec4,
        {m_builder.emit_constant_int(m_type_uint, x),
         m_builder.emit_constant_int(m_type_uint, y),
         m_builder.emit_constant_int(m_type_uint, z),
         m_builder.emit_constant_int(m_type_uint, w)});
}

// D3D11.3 3.1.3.1: a comparison with a NaN operand is false, except `ne`,
// which is true. Metal's Relaxed math mode -- chosen for every shader fxc
// compiled with refactoringAllowed, i.e. its default -- may compile a float
// compare as if no operand were NaN: `x != x` (fxc's isnan(x)) can fold to
// false, `x == x` and `x >= x` to true. SPIR-V's ordered and unordered
// compares are the ones D3D asks for, and SignedZeroInfNanPreserve (run())
// tells the MSL emitter to keep them so (honour_nan_in_compares). In a Safe
// library the plain operators already are IEEE-754's.
u32 DxbcTranslator::float_compare_result(Sm4Opcode opcode, u32 va, u32 vb) {
    m_ieee_compares = m_ieee_compares || !m_safe_math;
    u32 compare = 0;
    if (opcode == Sm4Opcode::NE) {
        compare = m_builder.emit_funord_ne(m_type_bvec4, va, vb);
    } else if (opcode == Sm4Opcode::EQ) {
        compare = m_builder.emit_ford_eq(m_type_bvec4, va, vb);
    } else if (opcode == Sm4Opcode::LT) {
        compare = m_builder.emit_ford_lt(m_type_bvec4, va, vb);
    } else {
        compare = m_builder.emit_ford_ge(m_type_bvec4, va, vb);
    }
    return m_builder.emit_select(m_type_uvec4, compare, m_const_u_ffff4,
                                 m_const_u_zero4);
}

// D3D11.3 3.1.3.2: denormals flush to sign-preserved zero at the input and
// output of every float operation; only raw mov/movc/swapc leave bits alone.
// Apple GPUs flush in arithmetic, but a negate/abs modifier or an x*1.0 that
// Metal folds away is a pure sign-bit operation that keeps the denormal.
// A program that leaves denormals to the implementation needs none of it.
u32 DxbcTranslator::flush_denormals(u32 value) {
    if (m_denormals_optional) return value;
    const u32 bits = m_builder.emit_bitcast(m_type_uvec4, value);
    const u32 exponent = m_builder.emit_bitwise_and(
        m_type_uvec4, bits,
        make_uvec4_imm(0x7F800000u, 0x7F800000u, 0x7F800000u, 0x7F800000u));
    const u32 denormal_or_zero = m_builder.emit_integer_compare(
        SpvOp::OpIEqual, m_type_bvec4, exponent, m_const_u_zero4);
    const u32 sign = m_builder.emit_bitwise_and(
        m_type_uvec4, bits,
        make_uvec4_imm(0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u));
    return m_builder.emit_bitcast(
        m_type_vec4,
        m_builder.emit_select(m_type_uvec4, denormal_or_zero, sign, bits));
}

// Whether @p operand is an immediate with a written lane of +-@p magnitude:
// the identity operands (x*1, x/1, x+0) Metal folds into a move. Unwritten
// lanes (fxc pads immediates with 0) do not count.
bool DxbcTranslator::immediate_has_magnitude(const Sm4Operand& operand,
                                             float magnitude,
                                             u32 write_mask) {
    if (!operand.is_immediate &&
        operand.type != Sm4OperandType::Immediate32) {
        return false;
    }
    const u32 mask = write_mask == 0u ? 0xFu : write_mask;
    for (u32 i = 0; i < 4u; ++i) {
        if ((mask & (1u << i)) != 0u &&
            std::fabs(operand.immediate[i]) == magnitude) {
            return true;
        }
    }
    return false;
}

// Lanes whose exponent is all ones: +-INF or NaN.
u32 DxbcTranslator::non_finite_lanes(u32 value) {
    const u32 exponent_mask =
        make_uvec4_imm(0x7F800000u, 0x7F800000u, 0x7F800000u, 0x7F800000u);
    const u32 exponent = m_builder.emit_bitwise_and(
        m_type_uvec4, m_builder.emit_bitcast(m_type_uvec4, value),
        exponent_mask);
    return m_builder.emit_integer_compare(SpvOp::OpIEqual, m_type_bvec4,
                                          exponent, exponent_mask);
}

// f32tof16 (22.13.2) under D3D11.3 3.2.2's conversion rules: round toward
// zero; a finite value beyond the half range becomes the largest half
// (0x7BFF), "NOT including signed infinity"; INF stays INF, NaN stays a NaN
// (its bits are free, 3.1.3); a result below the half denormal range (and
// every float32 denormal, flushed on input) is a sign-preserved zero.
//
// The GPU converts in one operation, but to the nearest half. A result larger
// than the input was rounded away from zero, the one from 65520 on to INF
// included: the half before it, one less in the bits, is the one asked for.
u32 DxbcTranslator::f32_to_f16_bits(u32 value) {
    const u32 half4 = m_builder.emit_type_vector(vx_type_half(), 4);
    const u32 ushort4 = m_builder.emit_type_vector(vx_type_u16(), 4);
    const u32 one = m_builder.emit_constant_int(vx_type_u16(), 1u);
    const u32 ones = m_builder.emit_constant_composite(ushort4, {one, one, one, one});
    const u32 nearest = m_builder.emit_unary_integer(SpvOp::OpFConvert, half4, value);
    const u32 bits = m_builder.emit_bitcast(ushort4, nearest);
    const auto magnitude = [&](u32 v) {
        return m_builder.emit_ext_inst(m_type_vec4, m_glsl_std450, kGlslStd450FAbs, {v});
    };
    const u32 widened = m_builder.emit_unary_integer(SpvOp::OpFConvert, m_type_vec4, nearest);
    const u32 rounded_up =
        m_builder.emit_ford_lt(m_type_bvec4, magnitude(value), magnitude(widened));
    const u32 result = m_builder.emit_select(
        ushort4, rounded_up, m_builder.emit_isub(ushort4, bits, ones), bits);
    return m_builder.emit_unary_integer(SpvOp::OpUConvert, m_type_uvec4, result);
}

} // namespace vitreo::graphics::dxbc_spirv_detail
