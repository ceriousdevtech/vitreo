// SPDX-License-Identifier: LGPL-2.1-only

/// @file dxbc_to_spirv_minmax_sample.cpp
/// @brief Texture addressing and MINIMUM_/MAXIMUM_ filtering.

#include "graphics/shaders/dxbc_to_spirv_internal.hpp"
#include "graphics/shaders/minmax_reduction.hpp"

namespace vitreo::graphics::dxbc_spirv_detail {

u32 DxbcTranslator::widen_1d_address(u32 address4, bool arrayed,
                                      bool normalized) {
    const u32 u = m_builder.emit_composite_extract(m_type_float, address4, {0});
    const u32 w = m_builder.emit_composite_extract(m_type_float, address4, {3});
    // 0.0f and integer 0 share a bit pattern, so one constant serves both.
    const u32 zero = m_builder.emit_constant_float(m_type_float, 0.0f);
    const u32 row = normalized
        ? m_builder.emit_constant_float(m_type_float, 0.5f)
        : zero;
    const u32 slice = arrayed
        ? m_builder.emit_composite_extract(m_type_float, address4, {1})
        : zero;
    return m_builder.emit_composite_construct(m_type_vec4,
                                              {u, row, slice, w});
}

// MINIMUM_ / MAXIMUM_ reduction filtering (D3D11.3 5.9.4.5.6): "fetches the
// same set of texels that a normal texture filter would fetch, but instead of
// blending the values ... returns the min() or max() of the texels fetched,
// on a per-component basis"; a texel the normal filter weights 0 does not
// contribute. The set is built here from 7.18.7 (point addressing: texel
// floor(u * size)), 7.18.8 (linear: floor(u * size - 0.5) and the next, the
// next one weighted by the fraction), 7.18.10 (mip selection: POINT
// floor(LOD + 0.5), LINEAR floor(LOD) and the next, weighted by the
// fraction) and 7.18.11 (LOD from coarse derivatives / sample_d gradients,
// isotropic or anisotropic, cube faces; bias, then MinLOD/MaxLOD with MinLOD
// winning; magnification iff the clamped LOD <= 0). Precision as WARP
// (d3d11_minmax_probe [quant]): texel-weight and LOD fractions round to 8
// bits, so a neighbour counts from a fraction of 9/4096 on and a second mip
// likewise, while a POINT address takes the full-precision floor. Each texel
// is fetched at its centre and mip through s#, bound POINT-filtered with the
// state's address modes and border (7.18.9 happens in the sampler; the border
// twin completes a colour Metal lacks), and reduced with minNum / maxNum
// (NaN-aware, 3.1 "D3D arithmetic precision rules").
//
// Anisotropic (2D only, as 7.18.11's ComputeAnisotropicLOD): the spec's LOD
// and ratio of anisotropy, WARP's effective MaxAnisotropy being the power of
// two at or below the state's (the frontend passes it), then probes along the
// major axis out to WARP's measured reach (below) -- 7.18.11 "D3D 11.3 will
// allow approximations"; this is the approximation WARP makes.
// emit_minmax_sample's phases, in the order it runs them, and the ids they
// pass on. The translator members the phases read are reached through
// same-named references, so each phase reads them when it runs, as before.
struct DxbcTranslator::MinMaxEmitter {
    MinMaxEmitter(DxbcTranslator& owner, const MinMaxSample& sample)
        : translator(owner),
          a(sample),
          b(owner.m_builder),
          tf(owner.m_type_float),
          tb(owner.m_type_bool),
          m_type_uint(owner.m_type_uint),
          m_type_int(owner.m_type_int),
          m_type_vec2(owner.m_type_vec2),
          m_type_vec3(owner.m_type_vec3),
          m_type_vec4(owner.m_type_vec4),
          m_type_ivec2(owner.m_type_ivec2),
          m_type_ivec3(owner.m_type_ivec3),
          m_type_ptr_push_uint(owner.m_type_ptr_push_uint),
          m_type_ptr_push_float(owner.m_type_ptr_push_float),
          m_glsl_std450(owner.m_glsl_std450),
          m_const_u0(owner.m_const_u0),
          m_derivative_control_capability_emitted(
              owner.m_derivative_control_capability_emitted) {}

    void sampler_state();
    void view_sizes();
    void coordinates();
    void level_of_detail();
    void derivatives(std::array<u32, 3>& dx, std::array<u32, 3>& dy);
    void texel_derivatives(const std::array<u32, 3>& dx,
                           const std::array<u32, 3>& dy,
                           std::array<u32, 3>& tx, std::array<u32, 3>& ty);
    void anisotropic_footprint(const std::array<u32, 3>& dx,
                               const std::array<u32, 3>& dy,
                               const std::array<u32, 3>& tx,
                               const std::array<u32, 3>& ty, u32 isotropic);
    void mip_selection();
    void anisotropy_probes();
    u32 fold_level(u32 level, const std::array<u32, 3>& size, u32 pu, u32 pv,
                   u32 pw, u32 ou, u32 ov, u32 level_on, u32 acc);
    u32 probe_loop();

    u32 push_block_var() { return translator.push_block_var(); }
    u32 make_uvec4_imm(u32 x, u32 y, u32 z, u32 w) {
        return translator.make_uvec4_imm(x, y, z, w);
    }

    u32 F(float v) { return b.emit_constant_float(tf, v); }
    u32 U(u32 v) { return b.emit_constant_int(m_type_uint, v); }
    u32 add(u32 x, u32 y) { return b.emit_fadd(tf, x, y); }
    u32 sub(u32 x, u32 y) { return b.emit_fsub(tf, x, y); }
    u32 mul(u32 x, u32 y) { return b.emit_fmul(tf, x, y); }
    u32 div(u32 x, u32 y) { return b.emit_fdiv(tf, x, y); }
    u32 sel(u32 c, u32 x, u32 y) { return b.emit_select(tf, c, x, y); }
    u32 ext(u32 type, u32 op, const std::vector<u32>& args) {
        return b.emit_ext_inst(type, m_glsl_std450, op, args);
    }
    u32 floor1(u32 x) { return ext(tf, kGlslStd450Floor, {x}); }
    u32 nmin(u32 x, u32 y) { return ext(tf, kGlslStd450NMin, {x, y}); }
    u32 nmax(u32 x, u32 y) { return ext(tf, kGlslStd450NMax, {x, y}); }
    u32 lt(u32 x, u32 y) { return b.emit_ford_lt(tb, x, y); }
    u32 ge(u32 x, u32 y) { return b.emit_ford_ge(tb, x, y); }
    u32 land(u32 x, u32 y) {
        return b.emit_logical(SpvOp::OpLogicalAnd, tb, x, y);
    }
    u32 lor(u32 x, u32 y) {
        return b.emit_logical(SpvOp::OpLogicalOr, tb, x, y);
    }
    u32 lnot(u32 x) { return b.emit_logical_not(tb, x); }
    u32 comp(u32 v, u32 i) {
        return b.emit_composite_extract(tf, v, {i});
    }
    std::array<u32, 3> level_size(u32 level);

    DxbcTranslator& translator;
    const MinMaxSample& a;
    SpirvBuilder& b;
    const u32 tf;
    const u32 tb;
    const u32& m_type_uint;
    const u32& m_type_int;
    const u32& m_type_vec2;
    const u32& m_type_vec3;
    const u32& m_type_vec4;
    const u32& m_type_ivec2;
    const u32& m_type_ivec3;
    const u32& m_type_ptr_push_uint;
    const u32& m_type_ptr_push_float;
    const u32& m_glsl_std450;
    const u32& m_const_u0;
    bool& m_derivative_control_capability_emitted;

    // sampler_state
    u32 true_{0};
    u32 bias{0};
    u32 min_lod{0};
    u32 max_lod{0};
    u32 max_aniso{0};
    u32 is_max{0};
    u32 anisotropic{0};
    u32 min_linear{0};
    u32 mag_linear{0};
    u32 mip_linear{0};
    // view_sizes
    bool filter_v{false};
    u32 size_type{0};
    u32 levels{0};
    std::array<u32, 3> size0{};
    // coordinates
    u32 cu{0}, cv{0}, cw{0}, layer{0};
    u32 ma_vec{0}, s_vec{0}, t_vec{0}, axis_major{0}, sc{0}, tc{0};
    u32 direction{0};
    // level_of_detail
    u32 lod{0};
    u32 aniso_ratio{0};
    u32 major_u{0}, major_v{0};
    bool may_be_anisotropic{false};
    // mip_selection
    u32 linear{0};
    u32 level0{0};
    u32 level1{0};
    u32 second_mip{0};
    std::array<u32, 3> size_l0{};
    std::array<u32, 3> size_l1{};
    // anisotropy_probes
    u32 probe_count{0};
    u32 reach{0}, step{0};
    u32 dir_u{0}, dir_v{0};
    u32 probing{0};  // bool id when probes may be anisotropic
};

// The sampler state and the filter it names.
void DxbcTranslator::MinMaxEmitter::sampler_state() {
    b.emit_capability(SpvCapability::ImageQuery);
    true_ = b.emit_integer_compare(SpvOp::OpIEqual, tb, m_const_u0,
                                   m_const_u0);

    // The sampler state: the D3D11 push block, or the descriptor-table
    // record when the caller already loaded it (a.slot is a register then
    // and has no meaning).
    const auto state_word = [&](u32 component) {
        return b.emit_load(
            m_type_uint,
            b.emit_access_chain(m_type_ptr_push_uint, push_block_var(),
                                {U(kPushMemberMinMaxSamplers), U(a.slot),
                                 U(component)}));
    };
    const u32 filter = a.filter_id != 0 ? a.filter_id : state_word(0);
    min_lod =
        a.min_lod_id != 0 ? a.min_lod_id : b.emit_bitcast(tf, state_word(1));
    max_lod =
        a.max_lod_id != 0 ? a.max_lod_id : b.emit_bitcast(tf, state_word(2));
    max_aniso = a.max_aniso_id != 0
                    ? a.max_aniso_id
                    : b.emit_convert_u_to_f(tf, state_word(3));
    bias =
        a.bias_id != 0
            ? a.bias_id
            : b.emit_load(tf, b.emit_access_chain(m_type_ptr_push_float,
                                                  push_block_var(),
                                                  {U(0), U(a.slot)}));
    const auto has = [&](u32 mask) {
        return b.emit_inotequal(tb, b.emit_bitwise_and(m_type_uint, filter,
                                                       U(mask)),
                                m_const_u0);
    };
    // D3D11_FILTER: 0x100 MINIMUM, 0x180 MAXIMUM; low bits 0x55 ANISOTROPIC,
    // else MIN (0x10) / MAG (0x04) / MIP (0x01) LINEAR.
    is_max = has(0x80u);
    anisotropic = b.emit_integer_compare(
        SpvOp::OpIEqual, tb, b.emit_bitwise_and(m_type_uint, filter, U(0x7Fu)),
        U(0x55u));
    min_linear = lor(anisotropic, has(0x10u));
    mag_linear = lor(anisotropic, has(0x04u));
    mip_linear = lor(anisotropic, has(0x01u));
}

std::array<u32, 3> DxbcTranslator::MinMaxEmitter::level_size(u32 level) {
    const u32 q = b.emit_image_query_size(size_type, a.image, level);
    std::array<u32, 3> r{};
    for (u32 i = 0; i < 2; ++i) {
        r[i] = b.emit_convert_s_to_f(
            tf, b.emit_composite_extract(m_type_int, q, {i}));
    }
    r[2] = a.volume ? b.emit_convert_s_to_f(
                          tf, b.emit_composite_extract(m_type_int, q, {2}))
                    : F(1.0f);
    return r;
}

// The view's mips and sizes.
void DxbcTranslator::MinMaxEmitter::view_sizes() {
    filter_v = !a.texture_1d;
    size_type = (a.volume || a.arrayed) ? m_type_ivec3 : m_type_ivec2;
    levels = b.emit_convert_s_to_f(
        tf, b.emit_image_query_levels(m_type_int, a.image));
    size0 = level_size(b.emit_constant_int(m_type_int, 0u));
}

// Normalized coordinates (face-local for a cube: 7.18.7), and the layer.
void DxbcTranslator::MinMaxEmitter::coordinates() {
    cw = F(0.0f);
    if (a.cube) {
        const u32 x = comp(a.coordinate, 0);
        const u32 y = comp(a.coordinate, 1);
        const u32 z = comp(a.coordinate, 2);
        if (a.arrayed) layer = comp(a.coordinate, 3);
        direction = b.emit_composite_construct(m_type_vec3, {x, y, z});
        const auto fabs1 = [&](u32 v) { return ext(tf, kGlslStd450FAbs, {v}); };
        const u32 ax = fabs1(x), ay = fabs1(y), az = fabs1(z);
        // "In the case of a tie, the following precedence should occur: Z,
        // Y, X."
        const u32 z_major = land(ge(az, ax), ge(az, ay));
        const u32 y_major = land(lnot(z_major), ge(ay, ax));
        const u32 positive =
            ge(sel(z_major, z, sel(y_major, y, x)), F(0.0f));
        const auto v3 = [&](float i, float j, float k) {
            return b.emit_constant_composite(m_type_vec3, {F(i), F(j), F(k)});
        };
        // Faces +X -X +Y -Y +Z -Z (5.3.8: the minor axes selected and
        // mirrored as u = sc / |ma|, v = tc / |ma|).
        const auto pick = [&](const std::array<u32, 6>& face) {
            const u32 xf = b.emit_select(m_type_vec3, positive, face[0], face[1]);
            const u32 yf = b.emit_select(m_type_vec3, positive, face[2], face[3]);
            const u32 zf = b.emit_select(m_type_vec3, positive, face[4], face[5]);
            return b.emit_select(m_type_vec3, z_major, zf,
                                 b.emit_select(m_type_vec3, y_major, yf, xf));
        };
        ma_vec = pick({v3(1, 0, 0), v3(-1, 0, 0), v3(0, 1, 0), v3(0, -1, 0),
                       v3(0, 0, 1), v3(0, 0, -1)});
        s_vec = pick({v3(0, 0, -1), v3(0, 0, 1), v3(1, 0, 0), v3(1, 0, 0),
                      v3(1, 0, 0), v3(-1, 0, 0)});
        t_vec = pick({v3(0, -1, 0), v3(0, -1, 0), v3(0, 0, 1), v3(0, 0, -1),
                      v3(0, -1, 0), v3(0, -1, 0)});
        axis_major = b.emit_dot(tf, direction, ma_vec);
        sc = b.emit_dot(tf, direction, s_vec);
        tc = b.emit_dot(tf, direction, t_vec);
        cu = add(mul(div(sc, axis_major), F(0.5f)), F(0.5f));
        cv = add(mul(div(tc, axis_major), F(0.5f)), F(0.5f));
    } else {
        cu = comp(a.coordinate, 0);
        cv = comp(a.coordinate, 1);  // a Texture1D's widened row (0.5)
        if (a.volume) cw = comp(a.coordinate, 2);
        if (a.arrayed) layer = comp(a.coordinate, 2);
    }
}

// The LOD's coordinate derivatives: coarse ones, or sample_d's gradients.
void DxbcTranslator::MinMaxEmitter::derivatives(std::array<u32, 3>& dx,
                                                std::array<u32, 3>& dy) {
    if (a.lod == MinMaxSample::Lod::Implicit) {
        // deriv_rtx_coarse / deriv_rty_coarse (22.5.2/3): the quad's first
        // lane's fine derivative, broadcast to the quad.
        if (!m_derivative_control_capability_emitted) {
            b.emit_capability(SpvCapability::DerivativeControl);
            m_derivative_control_capability_emitted = true;
        }
        b.emit_capability(SpvCapability::GroupNonUniform);
        b.emit_capability(SpvCapability::GroupNonUniformQuad);
        const u32 source = a.cube
            ? b.emit_composite_construct(
                  m_type_vec4, {comp(direction, 0), comp(direction, 1),
                                comp(direction, 2), F(0.0f)})
            : b.emit_composite_construct(m_type_vec4,
                                         {cu, cv, cw, F(0.0f)});
        const auto coarse = [&](SpvOp op) {
            return b.emit_quad_broadcast(
                m_type_vec4, U(3u),
                b.emit_derivative(op, m_type_vec4, source), m_const_u0);
        };
        const u32 ddx = coarse(SpvOp::OpDPdxFine);
        const u32 ddy = coarse(SpvOp::OpDPdyFine);
        for (u32 i = 0; i < 3; ++i) {
            dx[i] = comp(ddx, i);
            dy[i] = comp(ddy, i);
        }
    } else {
        for (u32 i = 0; i < 3; ++i) {
            dx[i] = comp(a.gradient_x, i);
            dy[i] = comp(a.gradient_y, i);
        }
    }
    if (a.texture_1d) {
        dx[1] = dx[2] = dy[1] = dy[2] = F(0.0f);
    } else if (!a.volume && !a.cube) {
        dx[2] = dy[2] = F(0.0f);
    }
}

// Texel-space derivatives: the size of the most detailed mip; on a
// cube, the face's (AxisMajor * d' - TC' * dMajor) / AxisMajor^2 at
// half the face size.
void DxbcTranslator::MinMaxEmitter::texel_derivatives(
    const std::array<u32, 3>& dx, const std::array<u32, 3>& dy,
    std::array<u32, 3>& tx, std::array<u32, 3>& ty) {
    if (a.cube) {
        const u32 half = mul(F(0.5f), size0[0]);
        const u32 am2 = mul(axis_major, axis_major);
        const auto project = [&](const std::array<u32, 3>& d,
                                 std::array<u32, 3>& out) {
            const u32 dv = b.emit_composite_construct(m_type_vec3,
                                                      {d[0], d[1], d[2]});
            const u32 ds = b.emit_dot(tf, dv, s_vec);
            const u32 dt = b.emit_dot(tf, dv, t_vec);
            const u32 dm = b.emit_dot(tf, dv, ma_vec);
            out[0] = mul(div(sub(mul(axis_major, ds), mul(sc, dm)), am2),
                         half);
            out[1] = mul(div(sub(mul(axis_major, dt), mul(tc, dm)), am2),
                         half);
            out[2] = F(0.0f);
        };
        project(dx, tx);
        project(dy, ty);
    } else {
        for (u32 i = 0; i < 3; ++i) {
            tx[i] = mul(dx[i], size0[i]);
            ty[i] = mul(dy[i], size0[i]);
        }
    }
}

// ComputeAnisotropicLOD's LOD and ratio, and the major axis.
void DxbcTranslator::MinMaxEmitter::anisotropic_footprint(
    const std::array<u32, 3>& dx, const std::array<u32, 3>& dy,
    const std::array<u32, 3>& tx, const std::array<u32, 3>& ty,
    u32 isotropic) {
    const u32 sq_x = add(mul(tx[0], tx[0]), mul(tx[1], tx[1]));
    const u32 sq_y = add(mul(ty[0], ty[0]), mul(ty[1], ty[1]));
    const u32 determinant = ext(
        tf, kGlslStd450FAbs,
        {sub(mul(tx[0], ty[1]), mul(tx[1], ty[0]))});
    const u32 major_x = lt(sq_y, sq_x);
    const u32 sq_major = sel(major_x, sq_x, sq_y);
    const u32 length_major = ext(tf, kGlslStd450Sqrt, {sq_major});
    const u32 ratio = div(sq_major, determinant);
    const u32 clamped_ratio = lt(max_aniso, ratio);
    u32 ratio1 = sel(clamped_ratio, max_aniso, ratio);
    const u32 length_minor =
        sel(clamped_ratio, div(length_major, max_aniso),
            div(determinant, length_major));
    ratio1 = sel(lt(length_minor, F(1.0f)),
                 nmax(F(1.0f), mul(ratio1, length_minor)), ratio1);
    // A zero-area or NaN footprint: the isotropic LOD.
    const u32 valid = ge(ratio, F(1.0f));
    const u32 anisotropic_lod =
        sel(valid, ext(tf, kGlslStd450Log2, {length_minor}), isotropic);
    lod = sel(anisotropic, anisotropic_lod, isotropic);
    aniso_ratio = sel(land(anisotropic, valid), ratio1, F(1.0f));
    major_u = sel(major_x, dx[0], dy[0]);
    major_v = sel(major_x, dx[1], dy[1]);
}

// The LOD (7.18.11).
void DxbcTranslator::MinMaxEmitter::level_of_detail() {
    aniso_ratio = F(1.0f);
    major_u = F(0.0f), major_v = F(0.0f);
    // ComputeAnisotropicLOD is Texture2D (and 2D arrays) only; WARP filters
    // a Texture1D isotropically too (d3d11_minmax_probe [tex] "T1 ...
    // MAX_ANISO ... grad": the isotropic LOD's mips).
    may_be_anisotropic = a.lod != MinMaxSample::Lod::Explicit &&
                         !a.cube && !a.volume && !a.texture_1d;
    if (a.lod == MinMaxSample::Lod::Explicit) {
        lod = add(a.lod_operand, bias);
    } else {
        std::array<u32, 3> dx{}, dy{};
        derivatives(dx, dy);
        std::array<u32, 3> tx{}, ty{};
        texel_derivatives(dx, dy, tx, ty);
        const auto length = [&](const std::array<u32, 3>& v) {
            return ext(tf, kGlslStd450Sqrt,
                       {add(add(mul(v[0], v[0]), mul(v[1], v[1])),
                            mul(v[2], v[2]))});
        };
        const u32 isotropic =
            ext(tf, kGlslStd450Log2, {nmax(length(tx), length(ty))});
        lod = isotropic;
        if (may_be_anisotropic) {
            anisotropic_footprint(dx, dy, tx, ty, isotropic);
        }
        lod = add(lod, bias);
        if (a.lod_operand != 0) lod = add(lod, a.lod_operand);  // sample_b
    }
}

// The clamped LOD, the filter it picks, and the one or two mips sampled.
void DxbcTranslator::MinMaxEmitter::mip_selection() {
    // "clampedLOD = max(MinLOD, min(MaxLOD, biasedLOD))"; magnification iff
    // clampedLOD <= 0.
    const u32 clamped = nmax(min_lod, nmin(max_lod, lod));
    const u32 magnify = ge(F(0.0f), clamped);
    linear = b.emit_select(tb, magnify, mag_linear, min_linear);
    // Mip selection on the LOD in 8.8 fixed point.
    const u32 bounded = nmax(F(-1.0f), nmin(clamped, levels));
    const u32 quantized = div(
        ext(tf, kGlslStd450RoundEven, {mul(bounded, F(256.0f))}), F(256.0f));
    const u32 floor_mip = floor1(quantized);
    const u32 has_second_mip = land(mip_linear, lt(floor_mip, quantized));
    const u32 nearest_mip = floor1(add(quantized, F(0.5f)));
    const u32 first_mip = sel(mip_linear, floor_mip, nearest_mip);
    const u32 top = sub(levels, F(1.0f));
    const auto clamp_level = [&](u32 m) { return nmax(F(0.0f), nmin(m, top)); };
    level0 = clamp_level(first_mip);
    level1 = clamp_level(add(first_mip, F(1.0f)));
    second_mip = land(has_second_mip, lt(level0, level1));
    const auto level_int = [&](u32 level) {
        return b.emit_convert_f_to_s(m_type_int, level);
    };
    size_l0 = level_size(level_int(level0));
    size_l1 = level_size(level_int(level1));
}

// Probes along the anisotropy line (one, at the coordinate, otherwise),
// placed as WARP places them (d3d11_minmax_probe [reach] sweeps the
// coordinate across a texel in 1/256 steps; [aniso] checks the extents):
// for a ratio r <= 2, two probes (r - 1) / 2 texels either side of the
// coordinate; above, N = the effective MaxAnisotropy probes, r / (N + 1)
// apart and centred on it, so the outermost sit r (N - 1) / (2 (N + 1))
// away. Distances are in texels of the mip sampled, along the major axis.
// A probe's position is floored to 1/256 texel (not rounded like the
// isotropic coordinate): the reach sweeps put every MINIMUM extent a
// step further out than the MAXIMUM one.
void DxbcTranslator::MinMaxEmitter::anisotropy_probes() {
    probe_count = U(1u);
    reach = F(0.0f), step = F(0.0f);
    dir_u = F(0.0f), dir_v = F(0.0f);
    probing = 0;
    if (may_be_anisotropic) {
        const u32 active = lt(F(1.0f), aniso_ratio);
        const u32 pair = ge(F(2.0f), aniso_ratio);
        const u32 n = nmax(F(1.0f), max_aniso);
        reach = sel(active,
                    sel(pair, mul(sub(aniso_ratio, F(1.0f)), F(0.5f)),
                        div(mul(aniso_ratio, sub(n, F(1.0f))),
                            mul(F(2.0f), add(n, F(1.0f))))),
                    F(0.0f));
        const u32 count = sel(active, sel(pair, F(2.0f), nmax(F(2.0f), n)),
                              F(1.0f));
        step = sel(active, div(mul(F(2.0f), reach),
                               nmax(F(1.0f), sub(count, F(1.0f)))),
                   F(0.0f));
        probe_count = b.emit_convert_f_to_u(m_type_uint, count);
        probing = active;
        // The major axis as a unit vector in texel space.
        const u32 texel_u = mul(major_u, size0[0]);
        const u32 texel_v = mul(major_v, size0[1]);
        const u32 inv = div(F(1.0f), ext(tf, kGlslStd450Sqrt,
                                         {add(mul(texel_u, texel_u),
                                              mul(texel_v, texel_v))}));
        dir_u = sel(active, mul(texel_u, inv), F(0.0f));
        dir_v = sel(active, mul(texel_v, inv), F(0.0f));
    }
}

// One mip's footprint at a probe, folded into `acc`.
// `ou` / `ov`: the probe's offset from the coordinate, in texels.
u32 DxbcTranslator::MinMaxEmitter::fold_level(u32 level,
                                              const std::array<u32, 3>& size,
                                              u32 pu, u32 pv, u32 pw, u32 ou,
                                              u32 ov, u32 level_on, u32 acc) {
    struct Axis {
        u32 first{0};
        u32 second{0};  // bool: the next texel is weighted
    };
    const auto axis = [&](u32 coordinate, u32 extent, i32 offset,
                          u32 probe_offset, u32 lane) {
        const u32 scaled = mul(coordinate, extent);
        u32 texel_space = sub(scaled, F(0.5f));
        if (probe_offset != 0) texel_space = add(texel_space, probe_offset);
        const u32 left = floor1(texel_space);
        const u32 fixed = mul(sub(texel_space, left), F(256.0f));
        const u32 nearest = ext(tf, kGlslStd450RoundEven, {fixed});
        const u32 fraction = div(
            probing != 0 ? sel(probing, floor1(fixed), nearest) : nearest,
            F(256.0f));
        const u32 carry = ge(fraction, F(1.0f));
        Axis out;
        out.first = sel(linear, sel(carry, add(left, F(1.0f)), left),
                        floor1(scaled));
        out.second =
            land(linear, land(lnot(carry), lt(F(0.0f), fraction)));
        if (a.offset_id != 0) {
            out.first = add(out.first,
                            b.emit_convert_s_to_f(
                                tf, b.emit_composite_extract(m_type_int, a.offset_id, {lane})));
        } else if (offset != 0) {
            out.first = add(out.first, F(static_cast<float>(offset)));
        }
        return out;
    };
    const Axis au = axis(pu, size[0], a.offset[0], ou, 0);
    const Axis av =
        filter_v ? axis(pv, size[1], a.offset[1], ov, 1) : Axis{};
    const Axis aw = a.volume ? axis(pw, size[2], a.offset[2], 0, 2) : Axis{};
    const auto centre = [&](u32 index, u32 extent) {
        return div(add(index, F(0.5f)), extent);
    };
    for (u32 du = 0; du < 2; ++du) {
        for (u32 dv = 0; dv < (filter_v ? 2u : 1u); ++dv) {
            for (u32 dw = 0; dw < (a.volume ? 2u : 1u); ++dw) {
                u32 include = level_on;
                if (du != 0) include = land(include, au.second);
                if (dv != 0) include = land(include, av.second);
                if (dw != 0) include = land(include, aw.second);
                const u32 tu = centre(
                    du != 0 ? add(au.first, F(1.0f)) : au.first, size[0]);
                const u32 tv = filter_v
                    ? centre(dv != 0 ? add(av.first, F(1.0f)) : av.first,
                             size[1])
                    : cv;
                u32 where = 0;
                if (a.cube) {
                    const u32 s_ndc = sub(mul(tu, F(2.0f)), F(1.0f));
                    const u32 t_ndc = sub(mul(tv, F(2.0f)), F(1.0f));
                    const auto scaled = [&](u32 vec, u32 scalar) {
                        return b.emit_fmul(
                            m_type_vec3, vec,
                            b.emit_composite_construct(
                                m_type_vec3, {scalar, scalar, scalar}));
                    };
                    const u32 dir = b.emit_fadd(
                        m_type_vec3, ma_vec,
                        b.emit_fadd(m_type_vec3, scaled(s_vec, s_ndc),
                                    scaled(t_vec, t_ndc)));
                    where = a.arrayed
                        ? b.emit_composite_construct(
                              m_type_vec4, {comp(dir, 0), comp(dir, 1),
                                            comp(dir, 2), layer})
                        : dir;
                } else if (a.volume) {
                    const u32 tw = centre(
                        dw != 0 ? add(aw.first, F(1.0f)) : aw.first,
                        size[2]);
                    where = b.emit_composite_construct(m_type_vec3,
                                                       {tu, tv, tw});
                } else if (a.arrayed) {
                    where = b.emit_composite_construct(m_type_vec3,
                                                       {tu, tv, layer});
                } else {
                    where = b.emit_composite_construct(m_type_vec2,
                                                       {tu, tv});
                }
                // OpSampledImage cannot be consumed in another block.
                // A descriptor-table reduction branches, so the sampled
                // image is built at the fetch. The D3D11 path passes the
                // image built in this same straight-line prefix.
                const u32 through =
                    a.sampler_id != 0
                        ? b.emit_sampled_image(a.sampled_image_type,
                                               a.image, a.sampler_id)
                        : a.sampled_image;
                u32 texel = b.emit_image_sample_explicit_lod(
                    m_type_vec4, through, where, level);
                const bool twinned =
                    a.twin_sampled_image != 0 || a.twin_sampler_id != 0;
                if (twinned) {
                    const u32 twin =
                        a.twin_sampler_id != 0
                            ? b.emit_sampled_image(a.sampled_image_type,
                                                   a.image,
                                                   a.twin_sampler_id)
                            : a.twin_sampled_image;
                    const u32 hi = b.emit_image_sample_explicit_lod(
                        m_type_vec4, twin, where, level);
                    texel = b.emit_fadd(
                        m_type_vec4, texel,
                        b.emit_fmul(m_type_vec4,
                                    b.emit_fsub(m_type_vec4, hi, texel),
                                    a.border_colour));
                }
                const u32 reduced = b.emit_select(
                    m_type_vec4, is_max,
                    ext(m_type_vec4, kGlslStd450NMax, {acc, texel}),
                    ext(m_type_vec4, kGlslStd450NMin, {acc, texel}));
                acc = b.emit_select(m_type_vec4, include, reduced, acc);
            }
        }
    }
    return acc;
}

// for (k = 0; k < probe_count; ++k) acc = fold(probe k); acc starts as NaN,
// which minNum / maxNum drop at the first texel.
u32 DxbcTranslator::MinMaxEmitter::probe_loop() {
    const u32 nan = b.emit_bitcast(m_type_vec4,
                                   make_uvec4_imm(0x7FC00000u, 0x7FC00000u,
                                                  0x7FC00000u, 0x7FC00000u));
    const u32 one_u = U(1u);
    const u32 pre = b.allocate_id();
    const u32 header = b.allocate_id();
    const u32 body = b.allocate_id();
    const u32 continue_block = b.allocate_id();
    const u32 merge = b.allocate_id();
    const u32 acc_next = b.allocate_id();
    const u32 k_next = b.allocate_id();
    b.emit_branch(pre);
    b.emit_label_id(pre);
    b.emit_branch(header);
    b.emit_label_id(header);
    const u32 acc = b.emit_phi(m_type_vec4, {{nan, pre}, {acc_next, continue_block}});
    const u32 k = b.emit_phi(m_type_uint, {{m_const_u0, pre}, {k_next, continue_block}});
    // OpLoopMerge must be the instruction immediately before the branch.
    const u32 continuing = b.emit_integer_compare(
        SpvOp::OpULessThan, tb, k, probe_count);
    b.emit_loop_merge(merge, continue_block);
    b.emit_branch_conditional(continuing, body, merge);
    b.emit_label_id(body);
    // This probe's offset, in texels of the mip sampled, along the axis.
    u32 ou = 0, ov = 0;
    if (may_be_anisotropic) {
        const u32 t = sub(mul(b.emit_convert_u_to_f(tf, k), step), reach);
        ou = mul(t, dir_u);
        ov = mul(t, dir_v);
    }
    u32 folded =
        fold_level(level0, size_l0, cu, cv, cw, ou, ov, true_, acc);
    folded = fold_level(level1, size_l1, cu, cv, cw, ou, ov, second_mip,
                        folded);
    b.emit_branch(continue_block);
    b.emit_label_id(continue_block);
    b.set_section(SpirvBuilder::Section::Functions);
    b.emit(SpvOp::OpVectorShuffle,
           {m_type_vec4, acc_next, folded, folded, 0u, 1u, 2u, 3u});
    b.emit(SpvOp::OpIAdd, {m_type_uint, k_next, k, one_u});
    b.emit_branch(header);
    b.emit_label_id(merge);
    return acc;
}

u32 DxbcTranslator::emit_minmax_sample(const MinMaxSample& a) {
    MinMaxEmitter e(*this, a);
    e.sampler_state();
    e.view_sizes();
    e.coordinates();
    e.level_of_detail();
    e.mip_selection();
    e.anisotropy_probes();
    return e.probe_loop();
}

// A descriptor-table translation cannot know at creation whether a sampler
// it reads will be a MINIMUM_ / MAXIMUM_ one (the sampler-state record says,
// at draw time), so every sample, sample_b, sample_l and sample_d through
// such a table carries the reduction behind the record's flag. Inlined at
// each site that is up to 32 fetches per instruction, and the Metal compile
// of a shader with tens of samples grew by seconds. The reduction is instead
// one out-of-line function per shape (the image and coordinate types, the
// LOD kind, the border twin), which spirv_to_msl keeps `noinline`: the
// shader carries one copy, and a site costs a call that only runs when the
// record asks for the reduction. An implicit LOD's coarse derivatives are
// taken at the call site, in the caller's quad (a derivative has no meaning
// in a called function's own control flow), and enter the helper as
// gradients; the LOD that follows is the same expression either way.
u32 DxbcTranslator::emit_minmax_sample_call(const MinMaxSample& a,
                                            u32 image_type) {
    auto& b = m_builder;
    const u32 tf = m_type_float;
    const bool twinned = a.twin_sampler_id != 0;
    const bool explicit_lod = a.lod == MinMaxSample::Lod::Explicit;
    const u32 coordinate_type = a.cube && a.arrayed ? m_type_vec4
                                : (a.cube || a.volume || a.arrayed) ? m_type_vec3
                                                                     : m_type_vec2;
    MinMaxHelper* helper = nullptr;
    for (MinMaxHelper& h : m_minmax_helpers) {
        if (h.image_type == image_type &&
            h.sampled_image_type == a.sampled_image_type &&
            h.coordinate_type == coordinate_type && h.texture_1d == a.texture_1d &&
            h.cube == a.cube && h.volume == a.volume && h.arrayed == a.arrayed &&
            h.explicit_lod == explicit_lod && h.twinned == twinned) {
            helper = &h;
            break;
        }
    }
    if (helper == nullptr) {
        MinMaxHelper h{};
        h.image_type = image_type;
        h.sampled_image_type = a.sampled_image_type;
        h.coordinate_type = coordinate_type;
        h.texture_1d = a.texture_1d;
        h.cube = a.cube;
        h.volume = a.volume;
        h.arrayed = a.arrayed;
        h.explicit_lod = explicit_lod;
        h.twinned = twinned;
        h.function = b.allocate_id();
        m_minmax_helpers.push_back(h);
        helper = &m_minmax_helpers.back();
    }
    const auto comp = [&](u32 v, u32 i) {
        return b.emit_composite_extract(tf, v, {i});
    };
    const u32 zero = b.emit_constant_float(tf, 0.0f);
    std::vector<u32> args{a.image, a.sampler_id};
    if (twinned) {
        args.push_back(a.twin_sampler_id);
        args.push_back(a.border_colour);
    }
    args.push_back(a.coordinate);
    args.push_back(a.lod_operand != 0 ? a.lod_operand : zero);
    if (!explicit_lod) {
        u32 dx = a.gradient_x;
        u32 dy = a.gradient_y;
        if (a.lod == MinMaxSample::Lod::Implicit) {
            // deriv_rtx_coarse / deriv_rty_coarse (22.5.2/3) of what the
            // reduction addresses: the cube direction, else (u, v, w).
            if (!m_derivative_control_capability_emitted) {
                b.emit_capability(SpvCapability::DerivativeControl);
                m_derivative_control_capability_emitted = true;
            }
            b.emit_capability(SpvCapability::GroupNonUniform);
            b.emit_capability(SpvCapability::GroupNonUniformQuad);
            const u32 source = b.emit_composite_construct(
                m_type_vec4,
                {comp(a.coordinate, 0), comp(a.coordinate, 1),
                 (a.cube || a.volume) ? comp(a.coordinate, 2) : zero, zero});
            const auto coarse = [&](SpvOp op) {
                return b.emit_quad_broadcast(
                    m_type_vec4, b.emit_constant_int(m_type_uint, 3u),
                    b.emit_derivative(op, m_type_vec4, source), m_const_u0);
            };
            dx = coarse(SpvOp::OpDPdxFine);
            dy = coarse(SpvOp::OpDPdyFine);
        }
        args.push_back(dx);
        args.push_back(dy);
    }
    if (a.offset_id != 0) {
        args.push_back(a.offset_id);
    } else {
        const auto I = [&](i32 v) {
            return b.emit_constant_int(m_type_int, static_cast<u32>(v));
        };
        args.push_back(b.emit_constant_composite(
            m_type_ivec4, {I(a.offset[0]), I(a.offset[1]), I(a.offset[2]), I(0)}));
    }
    args.push_back(a.filter_id);
    args.push_back(a.min_lod_id);
    args.push_back(a.max_lod_id);
    args.push_back(a.max_aniso_id);
    args.push_back(a.bias_id);
    return b.emit_function_call(m_type_vec4, helper->function, args);
}

u32 DxbcTranslator::minmax_reduction_gate() {
    if (m_minmax_reduction_gate == 0) {
        m_builder.set_section(SpirvBuilder::Section::TypesGlobals);
        m_minmax_reduction_gate = m_builder.allocate_id();
        m_builder.emit(SpvOp::OpSpecConstantFalse,
                       {m_type_bool, m_minmax_reduction_gate});
        m_builder.emit_decorate(m_minmax_reduction_gate, SpvDecoration::SpecId,
                                kMinMaxReductionSpecId);
        m_builder.emit_name(m_minmax_reduction_gate, kMinMaxReductionSpecName);
    }
    return m_minmax_reduction_gate;
}

bool DxbcTranslator::emit_minmax_helpers() {
    auto& b = m_builder;
    const u32 tf = m_type_float;
    for (usize index = 0; index < m_minmax_helpers.size(); ++index) {
        const MinMaxHelper h = m_minmax_helpers[index];
        std::vector<u32> types{h.image_type, m_type_sampler};
        if (h.twinned) {
            types.push_back(m_type_sampler);
            types.push_back(m_type_vec4);
        }
        types.push_back(h.coordinate_type);
        types.push_back(tf);
        if (!h.explicit_lod) {
            types.push_back(m_type_vec4);
            types.push_back(m_type_vec4);
        }
        types.push_back(m_type_ivec4);
        types.push_back(m_type_uint);
        for (u32 i = 0; i < 4; ++i) types.push_back(tf);
        const u32 function_type = b.emit_type_function(m_type_vec4, types);
        // FunctionControl DontInline (2); SPIRV-Cross writes every helper
        // always_inline, and spirv_to_msl rewrites these by name.
        b.emit_function_id(h.function, m_type_vec4, function_type, 2u);
        b.emit_name(h.function, "vitreoMinMaxSample" + std::to_string(index));
        std::vector<u32> p;
        for (const u32 type : types) p.push_back(b.emit_function_parameter(type));
        (void)b.emit_label();
        MinMaxSample a{};
        usize at = 0;
        a.image = p[at++];
        a.sampler_id = p[at++];
        if (h.twinned) {
            a.twin_sampler_id = p[at++];
            a.border_colour = p[at++];
        }
        a.coordinate = p[at++];
        a.lod_operand = p[at++];
        a.lod = h.explicit_lod ? MinMaxSample::Lod::Explicit
                               : MinMaxSample::Lod::Gradient;
        if (!h.explicit_lod) {
            a.gradient_x = p[at++];
            a.gradient_y = p[at++];
        }
        a.offset_id = p[at++];
        a.filter_id = p[at++];
        a.min_lod_id = p[at++];
        a.max_lod_id = p[at++];
        a.max_aniso_id = p[at++];
        a.bias_id = p[at++];
        a.sampled_image_type = h.sampled_image_type;
        a.texture_1d = h.texture_1d;
        a.cube = h.cube;
        a.volume = h.volume;
        a.arrayed = h.arrayed;
        const u32 reduced = emit_minmax_sample(a);
        b.emit_return_value(reduced);
        b.emit_function_end();
    }
    return true;
}

} // namespace vitreo::graphics::dxbc_spirv_detail
