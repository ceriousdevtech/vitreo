// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file direct_access.hpp
/// @brief The words with which translated code reaches guest memory directly.
///
/// Under JitConfig::linear64_jit_view the guest's memory lies a second time at
/// the guest's own addresses, with protections that enforce the guest's
/// (GuestMemory::enable_linear_jit_view). A DIRECT access is then one
/// instruction whose base register holds a guest address: no page lookup, no
/// window test, no base to add.
///
/// The hardware refuses an access outside the view, one its page's protection
/// denies, and an ordered one that crosses 16 bytes. The access has then done
/// nothing, and its word says all there is to know about it: what it does, how
/// wide, on which registers. So a site keeps no record of itself. On the first
/// refusal the word becomes a branch to the site's checked variant, built then
/// (linear_fault_direct.cpp).
///
/// One rule keeps these words apart from accesses to the host view, which have
/// the same encodings: a host view address is in X17 (or is X14 + index), and
/// a direct access never has X17 as its base (direct_access_base).
///
/// A 32-bit guest's view (JitConfig::linear32_jit_view) lies at a base of its
/// own, which X15 holds. A direct access there has two parts,
///
///     ADD    Xt, X15, Wbase, UXTW
///     LDAPUR | STLUR  Rt, [Xt, #disp]
///
/// and the first serves the accesses that follow through the same base. The
/// view's base is a multiple of 4 GiB, so the low half of the address is the
/// guest's, wherever the displacement carries it. Here the ADDRESS tells the
/// two views apart, not the register.

#include <core/cpu/jit/stencils.hpp>
#include <vitreo/common.hpp>

#include <string>

namespace vitreo::cpu::jit {

struct DirectAccess {
    enum class Kind : u8 {
        None,
        Load,      ///< LDAPUR
        Store,     ///< STLUR
        LoadQ,     ///< LDR/LDUR Q
        StoreQ,    ///< STR/STUR Q
        LoadPair,  ///< LDP Q, Q
        StorePair, ///< STP Q, Q
        Atomic,    ///< LDADDAL and the like, SWPAL
        Cas,       ///< CASAL
        Order,     ///< STADDL XZR: orders the vector store behind it
    };
    Kind kind{Kind::None};
    u8 width{0};  ///< bytes
    u8 base{0};
    u8 t{0};      ///< value, or where the result goes
    u8 t2{0};     ///< second register of a pair
    u8 s{0};      ///< operand of an atomic; a CAS compares with it
    i32 disp{0};

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return kind != Kind::None;
    }
    [[nodiscard]] constexpr bool vector() const noexcept {
        return kind == Kind::LoadQ || kind == Kind::StoreQ ||
               kind == Kind::LoadPair || kind == Kind::StorePair;
    }
    [[nodiscard]] constexpr bool atomic() const noexcept {
        return kind == Kind::Atomic || kind == Kind::Cas;
    }
    [[nodiscard]] constexpr bool writes() const noexcept {
        return kind != Kind::Load && kind != Kind::LoadQ && kind != Kind::LoadPair;
    }
};

/// Whether this process has stopped emitting direct accesses. The view refuses
/// every access to a 16 KiB host page part of which is not committed, and a
/// program that commits memory in 4 KiB steps (a browser's allocators do) puts
/// a large part of its data on such pages: its sites cost a fault each and then
/// run their checked variants, which are slower than a checked access emitted
/// in place. Decided once, from refused sites against translated instructions.
[[nodiscard]] bool direct_access_given_up() noexcept;

/// When this process stops, create the empty file @p path: later processes of
/// the same program start without the view, and have all that a process
/// without it has (stack windows, field sites). Call before translating.
void remember_direct_refusals_in(const std::string& path);

/// @p count more guest instructions have a translation with direct accesses.
void note_direct_instructions(u32 count) noexcept;

/// As in a new process, or in one that has given up; no thread may be
/// translating.
void reset_direct_refusals_for_test(bool given_up = false) noexcept;

/// Whether X@p reg can be the base of a direct access. X14 and X15 are the
/// host view and the check map, X19 and X20 CpuState and JitContext.
[[nodiscard]] constexpr bool direct_access_base(u8 reg) noexcept {
    return reg != 14 && reg != 15 && reg != 17 && reg != 19 && reg != 20 && reg != 31;
}

/// The same in a 32-bit guest's code: any register that holds no address of
/// Vitreo's own.
[[nodiscard]] constexpr bool direct32_access_base(u8 reg) noexcept {
    return reg != 14 && reg != 15 && reg != 19 && reg != 20 && reg != 31;
}

/// What @p word does if it is an access through its base register.
[[nodiscard]] constexpr DirectAccess decode_view_access(u32 word) noexcept {
    using K = DirectAccess::Kind;
    DirectAccess a;
    a.t = static_cast<u8>(word & 31u);
    a.base = static_cast<u8>((word >> 5) & 31u);
    const auto simm9 = [&] { return static_cast<i32>(word << 11) >> 23; };
    const u32 opc = (word >> 22) & 3u;
    if ((word & 0x3F200C00u) == 0x19000000u && opc < 2) {
        a.kind = opc == 0 ? K::Store : K::Load;
        a.width = static_cast<u8>(1u << (word >> 30));
        a.disp = simm9();
    } else if ((word & 0xFFA00C00u) == 0x3C800000u) {
        a.kind = opc == 2 ? K::StoreQ : K::LoadQ;
        a.width = 16;
        a.disp = simm9();
    } else if ((word & 0xFF800000u) == 0x3D800000u) {
        a.kind = opc == 2 ? K::StoreQ : K::LoadQ;
        a.width = 16;
        a.disp = static_cast<i32>((word >> 10) & 0xFFFu) * 16;
    } else if ((word & 0xFF800000u) == 0xAD000000u) {
        a.kind = (opc & 1u) == 0 ? K::StorePair : K::LoadPair;
        a.width = 32;
        a.t2 = static_cast<u8>((word >> 10) & 31u);
        a.disp = (static_cast<i32>(word << 10) >> 25) * 16;
    } else if (word == arm64::staddl_zero_x(a.base)) {
        a.kind = K::Order;
        a.width = 8;
    } else if ((word & 0x3FE00C00u) == 0x38E00000u) {
        const u32 op = (word >> 12) & 15u;
        if (op > 3 && op != 8) return {};
        a.kind = K::Atomic;
        a.width = static_cast<u8>(1u << (word >> 30));
        a.s = static_cast<u8>((word >> 16) & 31u);
    } else if ((word & 0x3FE0FC00u) == 0x08E0FC00u) {
        a.kind = K::Cas;
        a.width = static_cast<u8>(1u << (word >> 30));
        a.s = static_cast<u8>((word >> 16) & 31u);
    }
    if (a.kind == K::None) return {};
    return a;
}

/// What @p word does if it is a direct access.
[[nodiscard]] constexpr DirectAccess decode_direct_access(u32 word) noexcept {
    const DirectAccess a = decode_view_access(word);
    return direct_access_base(a.base) ? a : DirectAccess{};
}

/// The same for a 32-bit guest's code, where the address in the base register
/// still has to lie in the view.
[[nodiscard]] constexpr DirectAccess decode_direct32_access(u32 word) noexcept {
    const DirectAccess a = decode_view_access(word);
    return direct32_access_base(a.base) && !a.atomic() && a.kind != DirectAccess::Kind::Order
               ? a : DirectAccess{};
}

/// @p word with X@p base as its base and no displacement.
[[nodiscard]] constexpr u32 rebase_direct_access(u32 word, const DirectAccess& a,
                                                 u8 base) noexcept {
    using K = DirectAccess::Kind;
    switch (a.kind) {
    case K::Load: case K::Store:
        return arm64::ordered_unscaled(a.kind == K::Store, a.t, base, 0, a.width);
    case K::LoadQ: return arm64::ldr_q_uoff(a.t, base, 0);
    case K::StoreQ: return arm64::str_q_uoff(a.t, base, 0);
    case K::LoadPair: return arm64::ldp_q_off(a.t, a.t2, base, 0);
    case K::StorePair: return arm64::stp_q_off(a.t, a.t2, base, 0);
    default: return (word & ~(31u << 5)) | (u32{base} << 5);
    }
}

static_assert(decode_direct_access(arm64::ordered_unscaled(true, 1, 24, -8, 8)).kind ==
              DirectAccess::Kind::Store);
static_assert(decode_direct_access(arm64::ordered_unscaled(true, 1, 24, -8, 8)).disp == -8);
static_assert(decode_direct_access(arm64::ordered_unscaled(false, 1, 24, 255, 2)).width == 2);
static_assert(decode_direct_access(arm64::ordered_unscaled(false, 1, 24, 255, 2)).disp == 255);
static_assert(!decode_direct_access(arm64::ordered_unscaled(false, 1, 17, 0, 8)));
static_assert(decode_direct_access(arm64::ldr_q_uoff(16, 9, 2)).disp == 32);
static_assert(decode_direct_access(arm64::str_q_uoff(16, 9, 0)).kind ==
              DirectAccess::Kind::StoreQ);
static_assert(!decode_direct_access(arm64::str_q_uoff(16, 19, 4)));  // CpuState
static_assert(decode_direct_access(arm64::ldp_q_off(1, 2, 9, 0)).kind ==
              DirectAccess::Kind::LoadPair);
static_assert(decode_direct_access(arm64::stp_q_off(1, 2, 9, 0)).t2 == 2);
static_assert(decode_direct_access(arm64::lse_al(arm64::LseOp::Swp, 3, 4, 0, 9)).s == 4);
static_assert(decode_direct_access(arm64::casal(2, 0, 4, 9)).kind ==
              DirectAccess::Kind::Cas);
static_assert(!decode_direct_access(arm64::ldapr_x(0, 9)));  // a host view access
static_assert(decode_direct32_access(arm64::ordered_unscaled(false, 1, 17, 0, 8)));
static_assert(!decode_direct32_access(arm64::ordered_unscaled(false, 1, 14, 0, 8)));
static_assert(!decode_direct32_access(arm64::str_q_uoff(16, 19, 4)));  // CpuState
static_assert(decode_direct_access(arm64::staddl_zero_x(9)).kind ==
              DirectAccess::Kind::Order);
static_assert(rebase_direct_access(arm64::casal(2, 0, 4, 9),
                                   decode_direct_access(arm64::casal(2, 0, 4, 9)), 3) ==
              arm64::casal(2, 0, 4, 3));

/// The never-taken branch in front of each access of a checked variant. It
/// names where the variant does the access by calling out, and the fault
/// handler goes there if the access is refused.
[[nodiscard]] constexpr bool direct_variant_locator(u32 word, i64& to_bytes) noexcept {
    if ((word & 0xFF00001Fu) != 0xB500001Fu) return false;  // CBNZ XZR
    to_bytes = (static_cast<i64>(static_cast<i32>(word << 8) >> 13)) * 4;
    return true;
}

}  // namespace vitreo::cpu::jit
