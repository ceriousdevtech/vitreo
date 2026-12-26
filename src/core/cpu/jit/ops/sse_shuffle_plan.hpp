// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file sse_shuffle_plan.hpp
/// @brief Shortest NEON sequences for four-lane 32-bit shuffles
///        (PSHUFD, SHUFPS, SHUFPD).
///
/// No sequence reads its destination before writing all of it. Building the
/// result with one INS per lane does: INS keeps the other lanes, so each
/// shuffle waited for the previous one's scratch register, and a loop of
/// shuffles ran one lane insert at a time.

#include "core/cpu/jit/stencils.hpp"

#include <array>
#include <vitreo/common.hpp>

namespace vitreo::cpu::jit {

/// Result lanes, each a source lane: 0-3 of A, 4-7 of B.
using ShuffleLanes = std::array<u8, 4>;

class ShufflePlans {
public:
    /// Emit D := lanes of (Va, Vb) through @p emit, one word at a time.
    /// @p vt is a scratch register, distinct from the other three; @p vd may
    /// be a source.
    template <typename Emit>
    static void emit(Emit&& emit, u8 vd, u8 va, u8 vb, u8 vt, ShuffleLanes lanes) {
        const bool one = va == vb;
        if (one) for (u8& l : lanes) l &= 3;
        const ShufflePlans& plans = one ? single() : pair();
        const Plan& p = plans.m_plans[key(lanes)];
        const auto src = [&](u8 r) { return r == kA ? va : r == kB ? vb : vt; };
        if (p.first.op != Kind::None) emit(encode(p.first, p.second.op != Kind::None || p.inserts != 0 ? vt : vd, src));
        if (p.second.op != Kind::None) emit(encode(p.second, p.inserts != 0 ? vt : vd, src));
        if (p.first.op != Kind::None && p.inserts == 0) return;
        // A base value (A, B or the one computed in VT), then the lanes that
        // differ from it.
        const u8 base = p.first.op != Kind::None ? vt : src(p.base);
        u8 at = base;
        if (p.first.op == Kind::None && !(p.inserts == 1 && base == vd)) {
            at = p.inserts == 0 || (vd != va && vd != vb) ? vd : vt;
            if (at != base) emit(arm64::mov_v16b(at, base));
        }
        for (u8 i = 0; i < p.inserts; ++i) {
            const u8 l = lanes[p.lane[i]];
            emit(arm64::ins_v_elem(at, p.lane[i], l < 4 ? va : vb, l & 3, arm64::VS_S));
        }
        if (at != vd) emit(arm64::mov_v16b(vd, at));
    }

private:
    enum class Kind : u8 { None, Dup0, Dup1, Dup2, Dup3, Rev, Zip1, Zip2, Uzp1, Uzp2, Trn1, Trn2, Zip1D, Zip2D, Ext1, Ext2, Ext3 };
    static constexpr u8 kA = 0, kB = 1, kT = 2;
    struct Step { Kind op{Kind::None}; u8 n{0}, m{0}; };
    struct Plan {
        Step first, second;
        u8 base{kA};
        u8 inserts{0};
        std::array<u8, 4> lane{};
        u8 cost{0xFF};
    };
    std::array<Plan, 4096> m_plans{};  ///< by key(lanes)

    static constexpr usize key(const ShuffleLanes& l) noexcept {
        return static_cast<usize>(l[0] | (l[1] << 3) | (l[2] << 6) | (l[3] << 9));
    }
    static constexpr ShuffleLanes apply(Kind op, const ShuffleLanes& x, const ShuffleLanes& y) noexcept {
        switch (op) {
        case Kind::None: return x;
        case Kind::Dup0: return {x[0], x[0], x[0], x[0]};
        case Kind::Dup1: return {x[1], x[1], x[1], x[1]};
        case Kind::Dup2: return {x[2], x[2], x[2], x[2]};
        case Kind::Dup3: return {x[3], x[3], x[3], x[3]};
        case Kind::Rev: return {x[1], x[0], x[3], x[2]};
        case Kind::Zip1: return {x[0], y[0], x[1], y[1]};
        case Kind::Zip2: return {x[2], y[2], x[3], y[3]};
        case Kind::Uzp1: return {x[0], x[2], y[0], y[2]};
        case Kind::Uzp2: return {x[1], x[3], y[1], y[3]};
        case Kind::Trn1: return {x[0], y[0], x[2], y[2]};
        case Kind::Trn2: return {x[1], y[1], x[3], y[3]};
        case Kind::Zip1D: return {x[0], x[1], y[0], y[1]};
        case Kind::Zip2D: return {x[2], x[3], y[2], y[3]};
        case Kind::Ext1: return {x[1], x[2], x[3], y[0]};
        case Kind::Ext2: return {x[2], x[3], y[0], y[1]};
        case Kind::Ext3: return {x[3], y[0], y[1], y[2]};
        }
        return x;
    }
    template <typename Src>
    static u32 encode(const Step& s, u8 d, const Src& src) {
        const u8 n = src(s.n), m = src(s.m);
        switch (s.op) {
        case Kind::Dup0: case Kind::Dup1: case Kind::Dup2: case Kind::Dup3:
            return arm64::dup_v_elem_s(d, n, static_cast<u64>(s.op) - static_cast<u64>(Kind::Dup0));
        case Kind::Rev: return arm64::rev64_v4s(d, n);
        case Kind::Zip1: return arm64::zip1_v(d, n, m, arm64::VS_S);
        case Kind::Zip2: return arm64::zip2_v(d, n, m, arm64::VS_S);
        case Kind::Uzp1: return arm64::uzp1_v(d, n, m, arm64::VS_S);
        case Kind::Uzp2: return arm64::uzp2_v(d, n, m, arm64::VS_S);
        case Kind::Trn1: return arm64::trn1_v(d, n, m, arm64::VS_S);
        case Kind::Trn2: return arm64::trn2_v(d, n, m, arm64::VS_S);
        case Kind::Zip1D: return arm64::zip1_v(d, n, m, arm64::VS_D);
        case Kind::Zip2D: return arm64::zip2_v(d, n, m, arm64::VS_D);
        case Kind::Ext1: return arm64::ext_v16b(d, n, m, 4);
        case Kind::Ext2: return arm64::ext_v16b(d, n, m, 8);
        case Kind::Ext3: return arm64::ext_v16b(d, n, m, 12);
        case Kind::None: break;
        }
        return arm64::mov_v16b(d, n);
    }

    explicit ShufflePlans(bool one) {
        const ShuffleLanes a{0, 1, 2, 3};
        const ShuffleLanes b = one ? a : ShuffleLanes{4, 5, 6, 7};
        const auto offer = [&](const ShuffleLanes& r, const Plan& p) {
            Plan& at = m_plans[key(r)];
            if (p.cost < at.cost) at = p;
        };
        const auto each = [&](u8 regs, const ShuffleLanes& t, const auto& fn) {
            const auto val = [&](u8 r) -> const ShuffleLanes& { return r == kA ? a : r == kB ? b : t; };
            for (u8 n = 0; n < regs; ++n) {
                for (u8 k = static_cast<u8>(Kind::Dup0); k <= static_cast<u8>(Kind::Rev); ++k)
                    fn(Step{static_cast<Kind>(k), n, n}, apply(static_cast<Kind>(k), val(n), val(n)));
                for (u8 m = 0; m < regs; ++m)
                    for (u8 k = static_cast<u8>(Kind::Zip1); k <= static_cast<u8>(Kind::Ext3); ++k)
                        fn(Step{static_cast<Kind>(k), n, m}, apply(static_cast<Kind>(k), val(n), val(m)));
            }
        };
        Plan copy;
        copy.cost = 1;
        offer(a, copy);
        copy.base = kB;
        offer(b, copy);
        each(2, a, [&](const Step& s1, const ShuffleLanes& t) {
            Plan p;
            p.first = s1;
            p.cost = 1;
            offer(t, p);
            each(3, t, [&](const Step& s2, const ShuffleLanes& r) {
                Plan q = p;
                q.second = s2;
                q.cost = 2;
                offer(r, q);
            });
        });
        // The rest: the base with the fewest differing lanes, then an INS for
        // each of those. A computed base costs one word more than a copy the
        // renamer removes.
        for (usize k = 0; k < m_plans.size(); ++k) {
            const ShuffleLanes want{static_cast<u8>(k & 7), static_cast<u8>((k >> 3) & 7),
                                    static_cast<u8>((k >> 6) & 7), static_cast<u8>((k >> 9) & 7)};
            if (one && ((want[0] | want[1] | want[2] | want[3]) & 4) != 0) continue;
            const auto complete = [&](Plan p, const ShuffleLanes& have) {
                for (u8 i = 0; i < 4; ++i)
                    if (have[i] != want[i]) p.lane[p.inserts++] = i;
                p.cost = static_cast<u8>(p.inserts + (p.first.op != Kind::None ? 2 : 1));
                offer(want, p);
            };
            if (m_plans[k].cost <= 2) continue;
            Plan p;
            complete(p, a);
            p.base = kB;
            complete(p, b);
            each(2, a, [&](const Step& s1, const ShuffleLanes& t) {
                Plan q;
                q.first = s1;
                complete(q, t);
            });
        }
    }
    static const ShufflePlans& single() { static const ShufflePlans plans(true); return plans; }
    static const ShufflePlans& pair() { static const ShufflePlans plans(false); return plans; }
};

}  // namespace vitreo::cpu::jit
